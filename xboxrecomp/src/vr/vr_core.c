/*
 * vr_core.c -- the portable half of VR (vr_internal.h): the title's API,
 * the body frame, the stereo registers of each kept draw, the Touch
 * controllers as an Xbox pad, and the weapon wheel.
 *
 * The control scheme follows GoldenEye VR (MrSco/goldeneye-vr, MIT): the
 * trigger fires, the gun hand's A held opens the weapon select, a tap of A
 * cycles. The weapon select is the hand wheel (as in Half-Life: Alyx and the
 * HL2 VR mod; it replaced GoldenEye VR's five-wedge wheel): a ring of the
 * weapons round the gun hand, fixed in the room, the hand moved into a
 * wedge picking and A let go taking it.
 */
#include "vr_internal.h"
#include "vr_quest_pacing.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#ifndef _WIN32
#include <unistd.h>
#endif
#ifdef __ANDROID__
#include <sys/stat.h>
#endif

#include "config/recomp_config.h"
void d3d8_display_set_grade(float brightness, float contrast, float colour, float gamma,
                            float warmth);   /* d3d/d3d8_display.h */
int  xbox_D3D8LightsHalfState(void);         /* d3d/d3d8_xbox.h */
/* The device thread (d3d/d3d8_xbox.h, hle_d3d8_record.c): with it on, the
 * draws the title makes run on a thread of their own, later than it makes
 * them. A setter whose value those draws read (the eyes, the gun, the
 * glows, the scope) runs in turn with them (xbox_D3D8DeviceRun), and keeps
 * a copy for the title where the title reads it back (T, below); one that
 * answers the title, or that the title's own reads depend on at once,
 * waits for the thread instead (xbox_D3D8DeviceSync). Without the thread
 * each runs at once, as before. */
void xbox_D3D8DeviceRun(void (*fn)(const void *arg), const void *arg, size_t size);
void xbox_D3D8DeviceSync(const char *why);
int  xbox_D3D8DeviceSide(void);
int  xbox_D3D8DeviceThreadOn(void);
#define VR_DEVICE_RUN(fn, args) xbox_D3D8DeviceRun((fn), &(args), sizeof (args))

/* AMBIENT OCCLUSION is taken out for now: no row on the GRAPHICS page, never
 * drawn in play, neither a governor step nor a MEASURE SETTINGS step,
 * whatever a kept vr_ao or a preset says (the kept value stays in
 * vr_menu.conf for when it returns). RECOMP_VR_AO_TEST still draws it, for
 * research. */
#define VR_AO_REMOVED 1

#define WHEEL_HOLD_S     0.35       /* A held this long opens the wheel */
#define WHEEL_DEAD       0.5        /* stick radius before it points */
#define WHEEL_HYST_DEG   6.0        /* past a wedge's edge before leaving it */
/* The hand wheel's reach, from its middle in its own plane (its wedges are
 * drawn at these radii: vr_draw.c ring_layout, 720 design units across
 * VR_RING_PANEL_M). */
#define RING_MIDDLE_M    0.045      /* nearer: the middle, no change */
#define RING_OUTER_M     0.135      /* farther: the outer ring, when it has any */
#define RING_HYST_M      0.010      /* past a radius before leaving it */
#define TAP_PULSE_S      0.12       /* a tap's button, held this long for the title */
#define STICK_DEAD       0.15
#define PUNCH_SPEED      1.6        /* m/s forward from the head: a punch */
#define PUNCH_REACH      0.15       /* m in front of the head, at least, as it is thrown */
#define SWING_SPEED      2.5        /* m/s, any way: a swing (a gun's hit, xbox_vr_take_swing) */
#define SWING_REACH      0.10       /* m in front of the head, at least, as it is swung */
#define FLICK_HIT_SPEED  1.8        /* m/s: a hand this fast at a flick is hitting, not reloading */
#define FLICK_HIT_S      0.3        /* s: a punch or swing this near a flick makes it a hit */
#define FLICK_WAIT_S     0.1        /* s: a flick's reload waits this long (with PUNCH's MOTION) */

/* A gun's kick: back along the barrel and up, spring-damped. */
#define RECOIL_DECAY     18.0       /* 1/s */

enum {
    /* What a VR control may be bound to (vr_bind_* settings). */
    B_NONE = 0, B_A, B_B, B_X, B_Y, B_BLACK, B_WHITE, B_LT, B_RT, B_START, B_BACK,
    B_LTHUMB, B_RTHUMB, B_UP, B_DOWN, B_LEFT, B_RIGHT, B_COUNT
};
static const char *const k_bind_names[B_COUNT] = {
    "none", "a", "b", "x", "y", "black", "white", "lt", "rt", "start", "back",
    "lthumb", "rthumb", "up", "down", "left", "right"
};

/* The VR controls that can be bound, in stereo play. */
enum {
    C_A_TAP = 0, C_B, C_X, C_Y, C_LTRIG, C_LGRIP, C_RGRIP, C_LCLICK, C_RCLICK, C_MENU, C_COUNT
};
static const struct { const char *key; int def; } k_controls[C_COUNT] = {
    /* TimeSplitters 2's defaults (traced, docs/vr/ts2-game-hooks.md): the
     * d-pad right is the next weapon and Y reloads; X and B do nothing. */
    { "vr_bind_a_tap",   B_RIGHT }, /* next weapon */
    { "vr_bind_b",       B_Y },     /* reload */
    { "vr_bind_x",       B_A },
    { "vr_bind_y",       B_B },
    { "vr_bind_ltrigger", B_LT },
    { "vr_bind_lgrip",   B_NONE },
    { "vr_bind_rgrip",   B_NONE },  /* TimeSplitters 2: its alternate fire (xbox_vr_title_bind) */
    { "vr_bind_lclick",  B_LTHUMB }, /* crouch */
    /* Nothing: the game's aim mode (its zoom, which hides the gun) is not
     * wanted in VR, where the scope is on the gun, and a right stick click
     * is half of the VR menu's both-sticks click. */
    { "vr_bind_rclick",  B_NONE },
    { "vr_bind_menu",    B_START },
};

/* The GRAPHICS page's rows' values together: a preset (k_perf) or one of
 * the player's own slots. */
typedef struct {
    double eye;                         /* EYE RESOLUTION (the next start) */
    int    msaa;                        /* ANTI-ALIASING: 1, 2, 4 samples (the next start) */
    float  refresh;                     /* Hz */
    int    cpu, gpu, ss, sharpen, aniso, fov, glows, own, pools, shadows, ao;
    /* Added later; -1 leaves the row as it is (a slot kept by an older
     * build, and the presets that are not a headset's own): */
    int    sw;                          /* SPACEWARP: 0 off, 1 on, 2 motion, 3 motion B */
    int    dynres;                      /* DYNAMIC RESOLUTION */
    int    rate;                        /* the title's frame rate row, a VR_RATE_ (xbox_vr_menu_rate_choice) */
} PerfSet;
#define PERF_SLOTS 4
enum { VR_RATE_STEADY, VR_RATE_FULL, VR_RATE_AUTO };

/* -- the GRAPHICS page's presets --
 *
 * QUEST 3 and QUEST 2 are the headsets' own: the one for the headset the
 * game is running on is what a first start uses (read_settings; nothing
 * kept in vr_menu.conf or the settings file is changed by it), and either
 * can be picked from the PRESET row. Each is a whole mode -- the picture's
 * rows and how the frames are paced -- built on the one cadence that is
 * even: the title's 60 frames a second into a 120 Hz display, each a step
 * of the world, SpaceWarp making the frame between (On: the smooth one),
 * dynamic resolution holding the GPU's time. Measured on a Quest 3 (39
 * minutes of levels): at 1.0x
 * with every light on the GPU took 13.6 ms a title frame in Siberia at full
 * size (9 in 10 under 20.6), so the Quest 3's leaves out the screen-space
 * shadows, the dearest of the lights; the Quest 2's (about half the GPU,
 * never run: first guesses) draws the glows alone.
 *
 * BATTERY, BALANCED and QUALITY are older: the picture's rows only, the
 * pacing left as it is. Four slots keep the player's own (MY PRESETS: SAVE,
 * LOAD); CUSTOM is whatever was set by hand. Every one is at 120 Hz: 72 and
 * 90 Hz were found choppier and blurrier in the headset, and 60 does not go
 * evenly into either. First guesses, to be set from MEASURE SETTINGS.
 * (QUALITY's anti-aliasing has no foveation: the two are not drawn
 * together.)
 *
 * The ids are kept in vr_menu.conf (vr_perf_preset), so they do not move:
 * the headsets' own come after CUSTOM. k_perf is in the PRESET row's order. */
enum { PERF_BATTERY, PERF_BALANCED, PERF_QUALITY, PERF_SLOT0,
       PERF_CUSTOM = PERF_SLOT0 + PERF_SLOTS, PERF_QUEST2, PERF_QUEST3, PERF_IDS };
#define PERF_BUILT 5
static const struct { int id; const char *name; PerfSet v; } k_perf[PERF_BUILT] = {
    /*                            eye  msaa  Hz     cpu gpu ss shp aniso fov glow own pools shad ao  sw dyn rate */
    { PERF_QUEST3,   "Quest 3",  { 1.0, 1, 120.0f, 4,  4,  0, 3,  8,   4,  1,   1,  1,    0,   1,  1, 1, VR_RATE_STEADY } },
    { PERF_QUEST2,   "Quest 2",  { 1.0, 1, 120.0f, 4,  4,  0, 0,  4,   0,  1,   1,  0,    0,   0,  1, 1, VR_RATE_STEADY } },
    { PERF_BATTERY,  "Battery",  { 0.9, 1, 120.0f, 2,  1,  0, 0,  4,   3,  1,   1,  0,    0,   0, -1, -1, -1 } },
    { PERF_BALANCED, "Balanced", { 1.0, 1, 120.0f, 4,  4,  0, 0,  8,   2,  1,   1,  1,    1,   1, -1, -1, -1 } },
    { PERF_QUALITY,  "Quality",  { 1.0, 2, 120.0f, 3,  3,  0, 1,  16,  0,  1,   1,  1,    1,   2, -1, -1, -1 } },
};

/* A built-in preset's place in k_perf (the PRESET row), or -1: a slot, Custom. */
static int perf_at(int id)
{
    int k;

    for (k = 0; k < PERF_BUILT; k++)
        if (k_perf[k].id == id)
            return k;
    return -1;
}

/* This headset's own preset (vr_rt_device), or -1 where there is none (no
 * headset, a PC). */
static int perf_device_id(void)
{
    switch (vr_rt_device()) {
    case VR_DEVICE_QUEST2: return PERF_QUEST2;
    case VR_DEVICE_QUEST3: return PERF_QUEST3;
    default:               return -1;
    }
}

static const PerfSet *perf_device(void)
{
    int at = perf_at(perf_device_id());

    return at >= 0 ? &k_perf[at].v : NULL;
}

static struct VrCoreState {
    int     enabled, active, mode;
    double  upm;                    /* title units a metre */
    int     flip_z;                 /* the title's view space is left-handed */
    VrViews v;
    VrControls c, prev;
    double  now, last_now;
    VrPose  body;
    int     have_body;
    int     cam_from_head, cam_from_head_next;
    double  given_yaw, given_pitch;     /* the head angles the title last took */
    int     have_given;
    VrPose  cam;                    /* the camera of the frame being drawn, tracking space */
    int     draw_tag;
    int     tag_exact;                  /* xbox_vr_set_draw_hand_exact: the tag's hand, always */
    int     gun_sprite_snap;            /* xbox_vr_set_gun_sprites_at_muzzle */
    double  anchor[2][3];
    int     anchor_set[2];              /* by the title: the auto anchor stays out */
    int     anchor_fresh[2];            /* ... during this frame (both: two guns out) */
    int     gun_moved_over;             /* gun draws given to the other hand (last frame's) */
    double  gun_scale;
    double  gun_title_scale[2];         /* xbox_vr_set_gun_scale: the title's, by hand (0: 1) */
    double  gun_offset[3];              /* metres, in the hand: right, up, back */
    double  gun_angle;                  /* GUN ANGLE: degrees the gun is tipped in the hand, + up */
    double  aim_tip[2];                 /* ... how much of it is in S.v.aim now, by hand (angle_apply) */
    int     bare_hands;                 /* xbox_vr_set_bare_hands: fists, not guns, on the hands */
    double  recoil[2];

    /* the wheel */
    XboxVrWheelItem items[XBOX_VR_WHEEL_MAX];
    int     nitems, current_id;
    int     order[XBOX_VR_WHEEL_KINDS][XBOX_VR_WHEEL_MAX], n[XBOX_VR_WHEEL_KINDS];
    /* the VR menu */
    int     menu_open, menu_page, menu_sel, menu_dy, menu_dx;
    int     menu_redraw_ready, menu_redraw; /* title can draw a frozen level, chosen on open */
    int     menu_live;                  /* open over a game that goes on (vr_core_menu_live) */
    double  menu_ty, menu_tx;
    int     test_on, test_last, test_hold;  /* the button test: on, last control, held one */
    double  test_t0;                        /* when the held one went down */
    int     loose_2d;                       /* vr_core_loose_2d */
    double  glow_dist;                      /* metres: VR_EYES_GLOW */
    double  glow_depth;                     /* title units, the glow drawn next; 0 none */
    float   sprite_mid[2], sprite_scale;    /* vr_core_set_sprite_mid, xbox_vr_set_sprite_scale */
    int     menu_dirty;                     /* a choice to keep (menu_store_save) */
    double  menu_save_due;                  /* debounce ordinary edits, retry failed saves */
    /* the GRAPHICS page (VrPerfWants; the eye scale at the next start) */
    double  eye_scale;
    int     msaa, msaa_now;             /* ANTI-ALIASING: asked (the next start), and drawn now */
    float   want_refresh;
    int     cpu_level, gpu_level, supersample, sharpen, aniso, glows_on;
    int     own_lights;                 /* LIGHTS: VR (our own glows, xbox_vr_own_lights) or GAME */
    int     light_pools;                /* LIGHT POOLS: the lights light what is around them */
    int     light_shadows;              /* LIGHT SHADOWS: and are kept off what is behind something */
    int     ao;                         /* AMBIENT OCCLUSION: 0 off, 1 low, 2 high */
    int     foveation;                  /* 0 off .. 3 high, 4 Auto */
    int     perf_preset;                /* PRESET: a k_perf, PERF_SLOT0 + a slot, or PERF_CUSTOM */
    int     perf_slot_at;               /* MY PRESETS: the slot LOAD and SAVE act on */
    int     perf_slot_set[PERF_SLOTS];
    PerfSet perf_slot[PERF_SLOTS];
    /* MEASURE SETTINGS (the DEVELOPER page): each live setting in turn for a
     * few seconds of play, its GPU and CPU time a frame logged. */
    struct { int on, step, n; double t0; double gpu, cpu; PerfSet base; double res[16][2]; } meas;
    int     hide_piece;                 /* HIDE GUN PIECE: 0 off, 1..32 left, 33..64 right */
    /* the scope (xbox_vr_set_scope) */
    int     scope_layer;                /* vr_scope: the scene has a third layer */
    int     cull_safe, cull_checked;    /* consecutive views with ample overscan */
    int     scope_on, scope_vis;        /* the title's; and drawn this frame */
    double  scope_zoom, scope_normal;   /* degrees */
    double  scope_size, scope_up, scope_back;   /* the lens without an eyepiece: metres, on the grip */
    int     eyepiece_set;               /* xbox_vr_set_scope_eyepiece */
    int     sight;                      /* xbox_vr_set_scope_sight: XBOX_VR_SIGHT_* */
    int     muzzle_set;                 /* xbox_vr_set_scope_muzzle */
    float   muzzle[3];
    /* The guns as the title animates them, for the laser (vr_core_laser):
     * each hand's root draw's model-view this frame, the one where it rests
     * (xbox_vr_set_gun_rest), and the move from there, kept twice so the
     * laser reads a whole one: [copy][hand]. */
    float   gun_mv[2][16];
    float   gun_rest_mv[2][16];
    int     gun_rest_told, gun_at_rest, gun_rest_known[2], gun_rest_weapon;
    double  gun_delta[2][2][16];
    volatile int gun_delta_i, gun_delta_ok[2];
    int     spread;                     /* XBOX_VR_SPREAD_* (the GUN page) */
    float   eyepiece[3], eyepiece_w;
    double  lens_scale, lens_up, lens_back;     /* the menu's: of the eyepiece's width; metres */
    double  scope_fraction;             /* fraction of the layer used by the visible lens */
    double  scope_t;                    /* tan of the scope view's half-height */
    VrPose  scope_cam, scope_lens;      /* tracking space */
    int     piece_i[2], piece_said;     /* this frame's gun draws so far; logged choice */
    int     bind_set[C_COUNT];          /* the player's settings named this control's button */
    int     bind_menu[C_COUNT];         /* ... through the CONTROLS page earlier builds had */
    int     config_set[C_COUNT], config_bind[C_COUNT];  /* ... in the settings file */
    int     title_bind[C_COUNT];        /* the title's own (xbox_vr_title_bind), or -1 */
    int     store_applied, store_tick;  /* vr_menu.conf read and applied (menu_store_try_apply) */
    int     open, hand, cat, moved, sel[XBOX_VR_WHEEL_KINDS];
    int     remembered[XBOX_VR_WHEEL_KINDS];     /* an item id, or -1 */
    double  a_down_at;
    int     a_was, a_consumed, choice;
    int     fire_lock;
    int     pinned;                     /* xbox_vr_wheel_set_pinned: an id always at the wheel's bottom, or -1 */
    int     pinned_set;
    /* The hand wheel: a ring of the weapons fixed in the room where it
     * opened, round the gun hand; where the hand goes picks. */
    int     ring;                       /* the open panel is the ring */
    int     ring_item[VR_RING_SLOTS];   /* index into items, clockwise from the top, inner then outer */
    int     ring_id[VR_RING_SLOTS];     /* ... the weapon each wedge is, kept while it is open */
    int     ring_sel;                   /* the slot the hand is in; -1 the middle */
    int     ring_outer;                 /* the outer ring has any */
    VrV3    ring_o, ring_head;          /* its middle and the head when it opened (tracking space) */
    VrV3    ring_x, ring_y;             /* its right and up, as the panel is drawn (facing the head) */
    /* Gun handling (the GUN page): steadying with the off hand, the laser
     * sight, a flick down to reload. */
    int     two_hand, steady, off_near, two_guns_prev, anchor_fresh_any;
    /* HOLD BREATH (breath_*): with a scope up, the gun hand's stick held in
     * steadies the aim for up to BREATH_HOLD_S, a heartbeat on both hands,
     * then breath_rest seconds before the next. */
    int     breath_rest;                /* seconds; 0 off */
    int     breath_on, breath_q_set;
    double  breath_at, breath_ready, breath_beat, breath_dub, breath_last, breath_out;
    VrQ     breath_q;                   /* the steadied aim (tracking space) */
    int     laser;
    int     laser_barred;               /* xbox_vr_set_laser_allowed(0): not a gun in hand */
    int     gun_ammo;                   /* AMMO ON GUN: 0 off, 1 the title's own counter on each gun */
    struct { int set, shown; float x, y, at[3]; } gun_hud[2];  /* xbox_vr_set_gun_hud */
    float   gun_hud_screen[2];          /* the title's screen, its pixels */
    double  gun_hud_mm;                 /* vr_gun_ammo_mm: millimetres a pixel of the title's screen */
    /* HUD DRAWN (vr_hud_layer): 1 on the HUD's own layer, 0 in the eyes'
     * pictures; the pieces the title's frame placed there (bits) and where. */
    int     hud_layer;
    unsigned hud_placed;
    VrHudPiece hud_piece[VR_HUD_PIECES];
    /* WRIST HUD (xbox_vr_set_wrist_hud): each slot's named pixel and width,
     * the title's names and sizes for them, and the menu's choices. */
    struct { int set, shown; float x, y, w; } wrist[XBOX_VR_WRIST_SLOTS];
    struct { char label[16]; float mm; int on; } wrist_slot[XBOX_VR_WRIST_SLOTS];
    int     wrist_mode;                 /* 0 off, 1 raised to look, 2 always */
    int     wrist_side;                 /* 0 the back of the wrist, 1 the inside */
    int     wrist_lowered;              /* 0 hidden, 1 in view (as the title draws it) */
    int     wrist_hand[XBOX_VR_WRIST_SLOTS];  /* each slot's wrist: 0 the off hand's, 1 the left, 2 the right */
    int     wrist_raised[2];            /* each wrist raised to look, now (wrist_update) */
    double  wrist_scale[XBOX_VR_WRIST_SLOTS], wrist_along, wrist_out;
    int     flick;
    /* MENU PANEL (GENERAL page): this menu's panel curved round the head or
     * flat, how far ahead (metres), and how big (1: as wide as 1.555 times
     * that distance, the old square panel's text size). */
    int     menu_curved;
    double  menu_dist, menu_scale;
    /* Where the virtual screen is (the title's menus and cutscenes): put
     * where the head looks each time the screen comes up (screen_place). */
    int     screen_placed;
    VrPose  screen_at;
    int     vignette;                   /* COMFORT VIGNETTE: 0 off, 1 low, 2 high */
    /* CROUCH BY CROUCHING (xbox_vr_head_crouched): the standing height, from
     * the last recentre (metres, the play space's), and the camera's lift
     * while the title's crouch is the head's (xbox_vr_set_camera_lift). */
    int     crouch_head, crouch_on, stand_set;
    int     steps;                      /* STEPS MOVE YOU: the title walks its player by the head (xbox_vr_take_head_step) */
    int     ears;                       /* 3D SOUND: 1 measured ears, always (ears_setting; 0 and 2 for comparison) */
    int     room;                       /* ROOM ECHO: each level's echo, where the title gives one (xbox_vr_room_echo) */
    float   ear_roll;                   /* ...and the head's roll for it: radians, + with the right ear up */
    int     spacewarp;                  /* SPACEWARP (GRAPHICS page): 0 off, 1 on, 2 motion, 3 motion B */
    int     haze;                       /* HEAT HAZE (GRAPHICS page, PICTURE): 0 off, 1 VR's own, 2 the game's */
    int     lights_half;                /* HALF-RES LIGHTS (GRAPHICS page): d3d8_lights.c's half pass */
    int     render_thread;              /* RENDER THREAD (GRAPHICS page, CLOCKS): rhi_thread.c, from the next start */
    int     device_thread;              /* DEVICE THREAD (GRAPHICS page, CLOCKS): hle_d3d8_record.c, from the next start */
    /* The title's camera for the frame being built (xbox_vr_set_title_camera):
     * where it is and its axes, in the title's world and units. */
    int     tcam_set;
    double  tcam_pos[3], tcam_rot[9];   /* columns: right, up, forward */
    int     dynres;                     /* DYNAMIC RESOLUTION (GRAPHICS page): on */
    double  crouch_depth, stand_y, crouch_t, stand_t, cam_lift;
    /* The GRAPHICS page's PICTURE: a preset (VIS_CUSTOM once a value is changed by
     * hand) and its grade (d3d8_display_set_grade). */
    int     vis_preset;
    double  vis_bright, vis_contrast, vis_colour, vis_gamma, vis_warmth;
    double  vig;                        /* how much of it now, 0..1 (eased) */
    int     screen_dpad;                /* xbox_vr_set_screen_dpad: the off hand's stick is the d-pad on the screen */
    int     title_menu;                 /* xbox_vr_set_title_menu: the title's menu over the stereo view */
    int     glow_ztest;                 /* glows hidden by what is in front of them, per eye */
    double  flick_pitch, flick_t, flick_next;
    double  flick_at;                   /* a flick seen, its reload waiting (FLICK_WAIT_S); 0 none */
    int     flick_hand, flick_fast;     /* ... its hand, and whether that hand went as fast as a hit */
    double  hand_speed[2];              /* each hand's speed this frame, m/s (PUNCH's MOTION on) */
    int     gun_sway, arm_sway;         /* GUN SWAY, ARM SWAY: the title's own bob and sway of its gun, its fists */
    int     punch;                      /* PUNCH: MOTION (1), fists on the hands, punched by moving them; NATIVE (0) the game's */
    int     gun_melee;                  /* GUN MELEE: a gun thrown forward as a punch hits (the title's) */
    double  punch_reach[2], punch_t[2], punch_next[2], punch_at;
    int     punch_hand;                 /* the last punch's hand + 1, until taken */
    VrV3    swing_p[2];                 /* each hand a frame ago (a swing's speed) */
    double  swing_t[2], swing_next[2], swing_at;
    int     swing_hand;                 /* the last swing's hand + 1, until taken */
    double  sprite_z;                   /* the next 2D sprite's depth (its clip z / w) */
    double  sprite_box[6];              /* vr_core_set_sprite_box: x0 y0 x1 y1 z0 z1 */
    int     sprite_box_set;
    unsigned long muzzle_hits, muzzle_spread, muzzle_hand_left;   /* muzzle_sprite_hand's, for the log */
    int     world_sprites;              /* xbox_vr_set_world_sprites */
    unsigned long world_sprites_kept;   /* batches drawn while it is on, for the log */
    double  pulse_until[B_COUNT];

    /* turning */
    int     title_turns;            /* the title takes turns itself */
    double  turn_pending;
    int     snap_armed;

    /* haptics */
    /* Each hand's buzzes (haptic(), xbox_vr_haptic) and held levels
     * (xbox_vr_haptic_level), mixed in vr_core_take_haptic: the loudest is
     * felt. What was last sent, so a vibration is renewed, not restarted
     * every frame. */
    struct {
        struct { float amp, freq; double start, end; } v[6];
        struct { float val, freq; double at; } lv[XBOX_VR_HAPTIC_LEVELS];
        float  sent_amp, sent_freq;
        double sent_at, sent_end;
    } hap[2];
    int     haptics;                    /* HAPTICS: 0 off, 1 low, 2 normal, 3 strong */
    int     title_haptics;              /* xbox_vr_set_title_haptics */
    uint16_t rumble_l, rumble_r;

    /* the pad */
    uint16_t buttons;
    uint8_t  analog[8];
    int16_t  sticks[4];

    /* settings */
    int     bind[C_COUNT];
    int     snap;                   /* 0 smooth, else degrees */
    double  smooth_speed;           /* stick turn, title's own when smooth */
    int     left_handed;
    float   hud_dist, hud_deg, screen_dist, screen_deg;
    int     settings_read;
    /* The VR menu for a release: the finer rows of each page are hidden
     * until ADVANCED SETTINGS shows them (vr_menu_advanced), and the
     * DEVELOPER page -- the old TESTS -- has a tab only with vr_dev_menu=1. */
    int     menu_adv, dev_menu;
    /* PAGE LOCK (the top of every page): a bit a page (1 << P_*), kept in
     * vr_menu.conf (vr_page_locks). */
    unsigned page_locks;

    /* single pass (vr_core_eye_clip): the eyes in the title's own frame */
    int     single_pass, multiview_ok, gun_detect;
    unsigned gen;                       /* bumped whenever an eye's matrices would change */
    float   ref_proj[16];               /* the world's projection, for the HUD's plane */
    float   ref_za, ref_zb;             /* the slice of depth its draw had (vr_core_set_draw_depth) */
    int     ref_z_set;                  /* 0: the identity */
    float   draw_za, draw_zb;           /* vr_core_set_draw_depth: the next draw's */
    int     draw_z_own, draw_z_fresh;
    unsigned long band_sprites;         /* sprites put back from a slice of their own, for the log */
    float   gun_zw[2][8];               /* each hand's gun projection's z and w rows (the laser's depth) */
    int     gun_zw_set[2];
    int     laser_depth;                /* vr_laser_depth: 0 none, 1 the world's, 2 world and gun */
    double  laser_bias, laser_gun_bias; /* metres an occluder must be nearer than the beam */
    float   last_proj[16];              /* the last untagged 3D draw's, whatever its near plane (glow trace) */
    int     have_ref;
    double  world_near;                 /* the most common near plane, last frame */
    double  nears[8], last_nears[8];
    int     near_count[8], n_nears, last_count[8], last_n, last_total;
    /* The x and y scales of the projections through the world's near plane
     * (note_scale): this frame's, counted, and last frame's commonest (0
     * until there is one). Sprites go back through the world's alone. */
    float   scales[8][2], world_scale[2];
    int     scale_count[8], n_scales;
    unsigned long ref_refused;          /* draws at the world's near plane not taken (logged) */
    int     anchored[2];                /* the hand's gun anchor was taken this frame */
    int     gun_draws[2], gun_by_near, hud_draws, sprite_draws, eye_frames;
} S;

/* The settings as the start gave them, before the VR menu's kept choices:
 * the built-in defaults, this headset's preset, the settings file and the
 * environment (read_settings). PAGE DEFAULTS puts a page's rows back to
 * these (page_defaults). */
static struct VrCoreState g_def;

static void menu_store_try_apply(void);

/* 3D SOUND (xbox_vr_ears) is measured ears, always: 3D sound is how VR is
 * heard, so the menu offers no other, and a vr_3d_sound saved by an older
 * build (0 off, 2 the round head) is read as 1 -- the settings file and
 * the menu's store are not asked. RECOMP_VR_3D_SOUND in the environment
 * alone gives the other two back, to compare: 0 the left/right pan, 2 the
 * round head. The round head is otherwise only the fallback for a build
 * with no measured set (hle_dsound_3d.c). */
static int ears_setting(void)
{
    const char *e = getenv("RECOMP_VR_3D_SOUND");
    int n = (e && *e) ? atoi(e) : 1;

    if (n != 0 && n != 2)
        n = 1;
    if (n == 1)
        fprintf(stderr, "[VR] 3D sound: measured ears, the only setting (RECOMP_VR_3D_SOUND=0 "
                "or 2 hears the pan or the round head, for comparison)\n");
    else
        fprintf(stderr, "[VR] 3D sound: %s, from RECOMP_VR_3D_SOUND=%d (for comparison only)\n",
                n == 2 ? "the round head" : "off, the left/right pan", n);
    return n;
}

#define GUN_ANGLE_MAX 45.0              /* GUN ANGLE, degrees each way */
static double clampd(double v, double lo, double hi);

static void read_settings(void)
{
    int i, k;
    /* What the GRAPHICS page's rows start from: this headset's own
     * preset where it has one (a first start; the settings file, the
     * environment and vr_menu.conf still win, each row by itself). */
    const PerfSet *d;

    if (S.settings_read)
        return;
    S.settings_read = 1;
    d = perf_device();
    S.upm = recomp_config_float("RECOMP_VR_UNITS_PER_METRE", "vr_units_per_metre", 100.0);
    S.snap = recomp_config_int("RECOMP_VR_SNAP_TURN", "vr_snap_turn", 0);
    S.smooth_speed = recomp_config_float("RECOMP_VR_TURN_SPEED", "vr_turn_speed", 120.0);
    S.left_handed = recomp_config_bool("RECOMP_VR_LEFT_HANDED", "vr_left_handed", 0);
    S.menu_adv = recomp_config_bool("RECOMP_VR_MENU_ADVANCED", "vr_menu_advanced", 0);
    S.dev_menu = recomp_config_bool("RECOMP_VR_DEV_MENU", "vr_dev_menu", 0);
    S.hud_dist =(float)recomp_config_float("RECOMP_VR_HUD_DISTANCE", "vr_hud_distance", 1.4);
    S.loose_2d = recomp_config_bool("RECOMP_VR_LOOSE_2D", "vr_loose_2d", 1);
    S.glow_dist = recomp_config_float("RECOMP_VR_GLOW_DISTANCE", "vr_glow_distance", 6.0);
    S.scope_layer = recomp_config_bool("RECOMP_VR_SCOPE", "vr_scope", 1);
    S.scope_size = recomp_config_float("RECOMP_VR_SCOPE_SIZE", "vr_scope_size", 0.045);
    S.scope_up = recomp_config_float("RECOMP_VR_SCOPE_UP", "vr_scope_up", 0.075);
    S.scope_back = recomp_config_float("RECOMP_VR_SCOPE_BACK", "vr_scope_back", 0.06);
    S.lens_scale = recomp_config_float("RECOMP_VR_LENS_SCALE", "vr_lens_scale", 1.0);
    S.spread = recomp_config_int("RECOMP_VR_SPREAD", "vr_spread", XBOX_VR_SPREAD_AUTO);
    S.two_hand = recomp_config_bool("RECOMP_VR_TWO_HAND", "vr_two_hand", 1);
    S.breath_rest = recomp_config_int("RECOMP_VR_HOLD_BREATH", "vr_hold_breath", 5);
    S.laser = recomp_config_bool("RECOMP_VR_LASER", "vr_laser", 0);
    S.gun_ammo = recomp_config_int("RECOMP_VR_GUN_AMMO", "vr_gun_ammo", 1);
    S.gun_hud_mm = recomp_config_float("RECOMP_VR_GUN_AMMO_MM", "vr_gun_ammo_mm", 0.5);
    S.hud_layer = recomp_config_bool("RECOMP_VR_HUD_LAYER", "vr_hud_layer", 1);
    S.wrist_mode = recomp_config_int("RECOMP_VR_WRIST_HUD", "vr_wrist_hud", 1);
    S.wrist_side = recomp_config_int("RECOMP_VR_WRIST_SIDE", "vr_wrist_side", 0);
    S.wrist_lowered = recomp_config_int("RECOMP_VR_WRIST_LOWERED", "vr_wrist_lowered", 0);
    S.wrist_scale[0] = recomp_config_float("RECOMP_VR_WRIST_SIZE_0", "vr_wrist_size_0", 1.0);
    S.wrist_scale[1] = recomp_config_float("RECOMP_VR_WRIST_SIZE_1", "vr_wrist_size_1", 1.0);
    S.wrist_hand[0] = recomp_config_int("RECOMP_VR_WRIST_HAND_0", "vr_wrist_hand_0", 0);
    S.wrist_hand[1] = recomp_config_int("RECOMP_VR_WRIST_HAND_1", "vr_wrist_hand_1", 0);
    S.wrist_along = recomp_config_float("RECOMP_VR_WRIST_ALONG", "vr_wrist_along", 0.08);
    S.wrist_out = recomp_config_float("RECOMP_VR_WRIST_OUT", "vr_wrist_out", 0.035);
    S.laser_depth = recomp_config_int("RECOMP_VR_LASER_DEPTH", "vr_laser_depth", 2);
    S.laser_bias = recomp_config_float("RECOMP_VR_LASER_BIAS", "vr_laser_bias", 0.02);
    S.laser_gun_bias = recomp_config_float("RECOMP_VR_LASER_GUN_BIAS", "vr_laser_gun_bias", 0.005);
    S.menu_curved = recomp_config_bool("RECOMP_VR_MENU_CURVED", "vr_menu_curved", 0);
    S.menu_dist = recomp_config_float("RECOMP_VR_MENU_DISTANCE", "vr_menu_distance", 0.9);
    S.menu_scale = recomp_config_float("RECOMP_VR_MENU_SIZE", "vr_menu_size", 0.9);
    S.vignette = recomp_config_int("RECOMP_VR_VIGNETTE", "vr_vignette", 0);
    S.crouch_head = recomp_config_bool("RECOMP_VR_CROUCH_HEAD", "vr_crouch_head", 1);
    S.steps = recomp_config_bool("RECOMP_VR_STEPS", "vr_steps", 1);
    S.ears = ears_setting();
    S.room = recomp_config_bool("RECOMP_VR_ROOM_ECHO", "vr_room_echo", 1);
    /* On when asked, or by the research switch's probe (recomp_env.txt),
     * whose number is then the mode. */
    S.spacewarp = recomp_config_int("RECOMP_VR_SPACEWARP", "vr_spacewarp", d ? d->sw : 0);
    if (recomp_config_int("RECOMP_VR_SPACEWARP_PROBE", NULL, 0) > 0)
        S.spacewarp = recomp_config_int("RECOMP_VR_SPACEWARP_PROBE", NULL, 0);
    if (S.spacewarp < 0 || S.spacewarp > 3)
        S.spacewarp = 1;
    /* On by default, as it works well in the headset (its floor 0.85; 0.75
     * as the default bought nothing, vr_openxr.c dynres_read). */
    S.dynres = recomp_config_bool("RECOMP_VR_DYNRES", "vr_dynres", d ? d->dynres : 1);
    S.haptics = recomp_config_int("RECOMP_VR_HAPTICS", "vr_haptics", 2) & 3;
    S.crouch_depth = recomp_config_float("RECOMP_VR_CROUCH_DEPTH", "vr_crouch_depth", 0.30);
    S.crouch_t = S.stand_t = -1.0;
    S.vis_preset = recomp_config_int("RECOMP_VR_PRESET", "vr_preset", 0);
    S.vis_bright = recomp_config_float("RECOMP_VR_BRIGHTNESS", "vr_brightness", 1.0);
    S.vis_contrast = recomp_config_float("RECOMP_VR_CONTRAST", "vr_contrast", 1.0);
    S.vis_colour = recomp_config_float("RECOMP_VR_COLOUR", "vr_colour", 1.0);
    S.vis_gamma = recomp_config_float("RECOMP_VR_GAMMA", "vr_gamma", 1.0);
    S.vis_warmth = recomp_config_float("RECOMP_VR_WARMTH", "vr_warmth", 0.0);
    S.glow_ztest = recomp_config_bool("RECOMP_VR_GLOW_DEPTH_TEST", "vr_glow_depth_test", 1);
    S.flick = recomp_config_bool("RECOMP_VR_FLICK_RELOAD", "vr_flick_reload", 1);
    S.punch = recomp_config_bool("RECOMP_VR_PUNCH", "vr_punch", 1);
    S.gun_melee = recomp_config_bool("RECOMP_VR_GUN_MELEE", "vr_gun_melee", 1);
    S.gun_sway = recomp_config_bool("RECOMP_VR_GUN_SWAY", "vr_gun_sway", 0);
    S.arm_sway = recomp_config_bool("RECOMP_VR_ARM_SWAY", "vr_arm_sway", 0);
    S.lens_up = recomp_config_float("RECOMP_VR_LENS_UP", "vr_lens_up", 0.0);
    S.lens_back = recomp_config_float("RECOMP_VR_LENS_BACK", "vr_lens_back", 0.0);
    S.eye_scale = recomp_config_float("RECOMP_VR_EYE_SCALE", "vr_eye_scale", d ? d->eye : 1.2);
    S.msaa = recomp_config_int("RECOMP_VR_MSAA", "vr_msaa_v2", d ? d->msaa : 0);
    S.want_refresh = (float)recomp_config_int("RECOMP_VR_REFRESH", "vr_refresh", d ? (int)d->refresh : 90);
    /* Auto (4) by default: the runtime follows the load (vr_openxr.c
     * clocks_frame); 0-3 fix a level. */
    S.cpu_level = recomp_config_int("RECOMP_VR_CPU_LEVEL", "vr_cpu_level", d ? d->cpu : 4);
    S.gpu_level = recomp_config_int("RECOMP_VR_GPU_LEVEL", "vr_gpu_level", d ? d->gpu : 4);
    if (S.cpu_level < 0 || S.cpu_level > 4)
        S.cpu_level = 4;
    if (S.gpu_level < 0 || S.gpu_level > 4)
        S.gpu_level = 4;
    S.supersample = recomp_config_int("RECOMP_VR_SUPERSAMPLE", "vr_supersample", d ? d->ss : 0);
    S.sharpen = recomp_config_int("RECOMP_VR_SHARPEN", "vr_sharpen", d ? d->sharpen : 0);
    if (S.sharpen < 0 || S.sharpen > 3) S.sharpen = 0;
    S.foveation = recomp_config_int("RECOMP_VR_FOVEATION", "vr_foveation", d ? d->fov : 0);
    if (S.foveation < 0 || S.foveation > 4) S.foveation = 0;
    /* (On a headset with a preset of its own the texture filter is the
     * preset's; the runtime no longer puts 16x in the environment there,
     * which also kept the menu's kept choice from being read back.) */
    S.aniso = recomp_config_int("RECOMP_ANISO", "anisotropy", d ? d->aniso : 1);
    S.glows_on = recomp_config_bool("RECOMP_VR_GLOWS", "vr_glows", d ? d->glows : 1);
    S.own_lights = recomp_config_bool("RECOMP_VR_OWN_LIGHTS", "vr_own_lights", d ? d->own : 1);
    S.light_pools = recomp_config_bool("RECOMP_VR_LIGHT_POOLS", "vr_light_pools", d ? d->pools : 1);
    S.light_shadows = recomp_config_bool("RECOMP_VR_LIGHT_SHADOWS", "vr_light_shadows", d ? d->shadows : 1);
    S.ao = recomp_config_int("RECOMP_VR_AO", "vr_ao", d ? d->ao : 1);
    /* On: in the headset the half-resolution lights looked fine (it was off
     * until that was seen). */
    S.lights_half = recomp_config_bool("RECOMP_VR_LIGHTS_HALF", "vr_lights_half", 1);
    /* The render thread and the device thread: on by default on a Quest,
     * once both had run in the headset (Ice Station with a full set of bots
     * went from 48-55 frames a second to 60 with the device thread). Off
     * elsewhere, where neither has been played. A fresh install had them
     * off, so it did not get what a headset set up from the menu had. */
#ifdef __ANDROID__
    S.render_thread = recomp_config_bool("RECOMP_RHI_THREAD", "render_thread", d ? 1 : 0);
    S.device_thread = recomp_config_bool("RECOMP_D3D8_DEVICE_THREAD", "device_thread", d ? 1 : 0);
#else
    S.render_thread = recomp_config_bool("RECOMP_RHI_THREAD", "render_thread", 0);
    S.device_thread = recomp_config_bool("RECOMP_D3D8_DEVICE_THREAD", "device_thread", 0);
#endif
    /* VR's own heat haze by default, in place of the game's; 2 the game's,
     * 0 none. */
    S.haze = recomp_config_int("RECOMP_VR_HAZE", "vr_haze", 1);
    if (S.haze < 0 || S.haze > 2)
        S.haze = 1;
    S.perf_preset = recomp_config_int("RECOMP_VR_PERF_PRESET", "vr_perf_preset",
                                      d ? perf_device_id() : PERF_CUSTOM);
    if (S.perf_preset < 0 || S.perf_preset >= PERF_IDS)
        S.perf_preset = PERF_CUSTOM;
    S.hud_deg = (float)recomp_config_float("RECOMP_VR_HUD_HEIGHT", "vr_hud_height", 40.0);
    S.screen_dist = (float)recomp_config_float("RECOMP_VR_SCREEN_DISTANCE", "vr_screen_distance", 2.5);
    S.screen_deg = (float)recomp_config_float("RECOMP_VR_SCREEN_WIDTH", "vr_screen_width", 60.0);
    for (i = 0; i < C_COUNT; i++) {
        const char *v = recomp_config_lookup(NULL, k_controls[i].key);
        S.bind[i] = k_controls[i].def;
        S.bind_set[i] = 0;
        S.bind_menu[i] = 0;
        S.title_bind[i] = -1;
        if (v && *v)
            for (k = 0; k < B_COUNT; k++)
                if (!strcmp(v, k_bind_names[k])) {
                    S.bind[i] = k;
                    S.bind_set[i] = 1;
                }
        S.config_set[i] = S.bind_set[i];
        S.config_bind[i] = S.bind[i];
    }
    for (i = 0; i < XBOX_VR_WHEEL_KINDS; i++)
        S.remembered[i] = -1;
    S.gun_scale = recomp_config_float("RECOMP_VR_GUN_SCALE", "vr_gun_scale", 0.75);
    {
        const char *v = recomp_config_lookup("RECOMP_VR_GUN_OFFSET", "vr_gun_offset");
        S.gun_offset[0] = 0.0; S.gun_offset[1] = 0.0; S.gun_offset[2] = 0.0;
        if (v && *v)
            sscanf(v, "%lf,%lf,%lf", &S.gun_offset[0], &S.gun_offset[1], &S.gun_offset[2]);
    }
    S.gun_angle = clampd(recomp_config_float("RECOMP_VR_GUN_ANGLE", "vr_gun_angle", 0.0),
                         -GUN_ANGLE_MAX, GUN_ANGLE_MAX);
    /* The eyes drawn in the title's own frame through multiview, instead of
     * the frame drawn again for each eye (vr_internal.h). 0 is the replay,
     * kept as the fallback. */
    S.single_pass = recomp_config_bool("RECOMP_VR_SINGLE_PASS", "vr_single_pass", 1);
    S.gun_detect = recomp_config_bool("RECOMP_VR_GUN_DETECT", "vr_gun_detect", 1);
    g_def = S;                          /* what PAGE DEFAULTS goes back to */
    menu_store_try_apply();             /* the VR menu's choices from the last run */
    S.flip_z = 1;
    S.choice = -1;
    S.current_id = -1;
}

/* ── runtime -> core ──────────────────────────────────────────────────── */

void vr_core_set_enabled(int on) { read_settings(); S.enabled = on; }
void vr_core_set_active(int on) { S.active = on; }

/* The virtual screen put where the head looks, so the game's menus and 2D
 * screens start in the player's line of sight rather than where the screen
 * was centred before: each time it comes up -- the title leaves stereo, or
 * the app starts on it -- level, at the head's height and heading,
 * screen_dist ahead; there it stays until it goes and comes again, or a
 * recentre puts it ahead once more. */
static void screen_place(void)
{
    if (S.mode == XBOX_VR_MODE_STEREO) {
        S.screen_placed = 0;
        return;
    }
    if (S.screen_placed || !S.v.valid)
        return;
    S.screen_at.q = q_from_yaw(q_yaw(S.v.head.q));
    S.screen_at.p = S.v.head.p;
    S.screen_placed = 1;
    fprintf(stderr, "[VR] the screen put ahead of the head: heading %.0f deg\n",
            q_yaw(S.screen_at.q) * 180.0 / M_PI);
}

VrPose vr_core_screen_pose(void)
{
    screen_place();
    return S.screen_placed ? S.screen_at : S.body;
}

void vr_core_recenter(void)
{
    if (!S.v.valid)
        return;
    S.body.q = q_from_yaw(q_yaw(S.v.head.q));
    S.body.p = S.v.head.p;
    S.have_body = 1;
    S.screen_placed = 0;                /* the screen ahead again (screen_place) */
    /* Standing is where the head is now (stand up straight to recentre;
     * recentre again after sitting down). */
    S.stand_y = S.v.head.p.y;
    S.stand_set = 1;
    S.stand_t = -1.0;
    S.gen++;
    fprintf(stderr, "[VR] recentred: body at (%.2f, %.2f, %.2f) m, heading %.0f deg\n",
            S.body.p.x, S.body.p.y, S.body.p.z, q_yaw(S.body.q) * 180.0 / M_PI);
}

static void sound_head_publish(void);

/* The camera of the frame being drawn: the body, or the body turned by the
 * head when the title steers by it. */
static void update_camera(void)
{
    VrPose c = S.body;

    if (S.cam_from_head && (S.have_given || S.v.valid)) {
        /* The camera the title built its frame with: the head angles it was
         * handed, not the head now. The eyes are then drawn relative to
         * that camera, so a head that turned since moves the picture by
         * exactly that turn instead of the world swimming with it. */
        double yaw = S.have_given ? S.given_yaw : q_yaw(S.v.head.q) - q_yaw(S.body.q);
        double pitch = S.have_given ? S.given_pitch : q_pitch(S.v.head.q);
        c.q = q_norm(q_mul(q_mul(S.body.q, q_from_yaw(yaw)), q_axis_angle(v3(1, 0, 0), pitch)));
    }
    /* The title's eye lowered for a crouch the head made (the head's own
     * height shows it already): the camera that much lower in the room, so
     * everything drawn from it -- eyes, hands, guns, shots -- is that much
     * higher, and the view drops with the head, once. */
    c.p.y -= S.cam_lift;
    S.cam = c;
    S.gen++;
    sound_head_publish();       /* the head against this camera, for 3D sound */
}

/* ── the scope ─────────────────────────────────────────────────────────
 *
 * While the title's zoom is up (xbox_vr_set_scope) the scene's third layer
 * is drawn from the gun hand's aim (its controller's aim pose, on the shot
 * line), through a square projection narrow enough that the lens -- a disc
 * scope_size across on the gun's eyepiece, scope_up above and scope_back
 * behind the grip -- magnifies as the title's zoom does:
 *
 *   M = tan(normal / 2) / tan(zoom / 2),   tan(half-height) = tan(lens) / M
 *
 * where tan(lens) is the lens's half-size over its distance from the head.
 * The headset's own view never zooms (GoldenEye VR found that the way to do
 * it). The runtime shows the layer on the lens (vr_core_scope_view). */
static double clampd(double v, double lo, double hi);

/* The lens is a square. Bound it by its circumscribed sphere, with
 * room for hand motion. Reject only if it misses BOTH eye frusta. */
static int scope_in_eye(int e)
{
    VrV3 p = pose_apply(pose_inv(S.v.eye[e]), S.scope_lens.p);
    double l = S.v.tan_l[e], r = S.v.tan_r[e], u = S.v.tan_u[e], b = S.v.tan_d[e];
    double radius = 0.71 * S.scope_size + 0.04;
    double z = -p.z, far_z = z + radius;
    if (!(l < 0 && r > 0 && b < 0 && u > 0 && radius > 0))
        return 1;
    return far_z >= 0 && p.x + radius >= l * far_z && p.x - radius <= r * far_z &&
           p.y + radius >= b * far_z && p.y - radius <= u * far_z;
}

static void scope_update(void)
{
    int hand = S.left_handed ? XBOX_VR_HAND_LEFT : XBOX_VR_HAND_RIGHT;
    VrPose off;
    double d, tl, m;

    S.scope_vis = 0;
    if (!S.scope_layer || !S.scope_on || !S.v.valid || !S.v.hand_valid[hand])
        return;
    S.scope_cam = S.v.aim[hand];
    if (S.muzzle_set) {
        /* The view starts where the shots leave, along the aim they take
         * (xbox_vr_hand_aim): the lens's middle is the shot's line, at
         * any range. From the aim point it ran a few centimetres beside
         * it, which at a head's width decided hits. */
        float in[3], out[3];
        double s = S.flip_z ? -1.0 : 1.0, u = S.upm > 0.0 ? S.upm : 1.0;
        in[0] = S.muzzle[0]; in[1] = S.muzzle[1]; in[2] = S.muzzle[2];
        if (xbox_vr_gun_point(hand, in, out))
            S.scope_cam.p = pose_apply(S.cam, v3(out[0] / u, out[1] / u, out[2] / u * s));
    }
    if (S.eyepiece_set) {
        /* On the model's eyepiece, through the gun's own matrix (the title's
         * camera space), then into the room; the menu's offsets along the
         * aim (up, back). */
        float in[3], out[3];
        double s = S.flip_z ? -1.0 : 1.0, u = S.upm > 0.0 ? S.upm : 1.0;
        VrV3 c;
        in[0] = S.eyepiece[0]; in[1] = S.eyepiece[1]; in[2] = S.eyepiece[2];
        xbox_vr_gun_point(hand, in, out);
        c = v3(out[0] / u, out[1] / u, out[2] / u * s);
        S.scope_lens.p = pose_apply(S.cam, c);
        S.scope_lens.p = v3_add(S.scope_lens.p, q_rotate(S.v.aim[hand].q, v3(0.0, S.lens_up, S.lens_back)));
        S.scope_lens.q = S.v.aim[hand].q;
        /* Half as large again as the model's eyepiece: the picture reads
         * better than a lens the true size. The menu's SCOPE LENS scales
         * that. */
        S.scope_size = 1.5 * S.eyepiece_w / u * (S.gun_scale > 0.05 ? S.gun_scale : 1.0) *
                       (S.lens_scale > 0.1 ? S.lens_scale : 1.0);
    } else {
        off = pose_ident();
        off.p = v3(0.0, S.scope_up, S.scope_back);
        S.scope_lens = pose_mul(S.v.grip[hand], off);
    }
    /* The lens stays on the eyepiece, however close the eye comes: drawn
     * into the eyes' pictures it is not lost near the eye, and a lens moved
     * out in front of it (tried) left the rifle. */
    d = v3_len(v3_sub(S.scope_lens.p, S.v.head.p));
    if (d < 0.04) d = 0.04;
    if (d > 0.8) d = 0.8;
    tl = (S.scope_size > 0.005 ? S.scope_size : 0.045) * 0.5 / d;
    m = tan(clampd(S.scope_normal, 10.0, 120.0) * 0.5 * M_PI / 180.0) /
        tan(clampd(S.scope_zoom, 0.5, 120.0) * 0.5 * M_PI / 180.0);
    if (m < 1.0) m = 1.0;
    S.scope_t = tl / m;
    if (S.sight != XBOX_VR_SIGHT_DOT) {
        if (!scope_in_eye(0) && !scope_in_eye(1))
            return;
        /* The nearer eye sets the resolution. Preserve the original
         * maximum when sighting, including a lens close to just one eye. */
        double left = v3_len(v3_sub(S.scope_lens.p, S.v.eye[0].p));
        double right = v3_len(v3_sub(S.scope_lens.p, S.v.eye[1].p));
        double near_eye = fmin(left, right);
        S.scope_fraction = vr_scope_fraction(S.scope_size / fmax(near_eye, 0.01), S.scope_fraction);
    }
    S.scope_vis = 1;
}

/* The values the title reads back of what it set, as it set them: under the
 * device thread S has them only once the draws before have run. */
static struct {
    int draw_tag;
    int scope_on, sight;
} T;

/* The setters' arguments, for xbox_D3D8DeviceRun: up to four numbers and two
 * whole ones. */
typedef struct { int i[2]; float f[4]; } VrSetArgs;

static void set_scope_run(const void *p)
{
    const VrSetArgs *a = (const VrSetArgs *)p;

    if (a->i[0] != S.scope_on)
        fprintf(stderr, "[VR] scope %s (%.1f of %.1f degrees)\n", a->i[0] ? "up" : "down",
                (double)a->f[0], (double)a->f[1]);
    S.scope_on = a->i[0];
    S.scope_zoom = a->f[0];
    S.scope_normal = a->f[1];
}

void xbox_vr_set_scope(int on, float zoom_fov, float normal_fov)
{
    VrSetArgs a;

    memset(&a, 0, sizeof a);
    a.i[0] = on;
    a.f[0] = zoom_fov;
    a.f[1] = normal_fov;
    T.scope_on = on;
    VR_DEVICE_RUN(set_scope_run, a);
}

static void set_scope_eyepiece_run(const void *p)
{
    const VrSetArgs *a = (const VrSetArgs *)p;

    S.eyepiece_set = a->f[3] > 0.0f;
    S.eyepiece[0] = a->f[0];
    S.eyepiece[1] = a->f[1];
    S.eyepiece[2] = a->f[2];
    S.eyepiece_w = a->f[3];
}

void xbox_vr_set_scope_eyepiece(float x, float y, float z, float width)
{
    VrSetArgs a;

    memset(&a, 0, sizeof a);
    a.f[0] = x;
    a.f[1] = y;
    a.f[2] = z;
    a.f[3] = width;
    VR_DEVICE_RUN(set_scope_eyepiece_run, a);
}

static void set_scope_sight_run(const void *p)
{
    S.sight = *(const int *)p;
}

void xbox_vr_set_scope_sight(int kind)
{
    kind = kind == XBOX_VR_SIGHT_SQUARE || kind == XBOX_VR_SIGHT_DOT ? kind : XBOX_VR_SIGHT_ROUND;
    T.sight = kind;
    VR_DEVICE_RUN(set_scope_sight_run, kind);
}

static void set_laser_allowed_run(const void *p)
{
    S.laser_barred = !*(const int *)p;
}

void xbox_vr_set_laser_allowed(int allowed)
{
    VR_DEVICE_RUN(set_laser_allowed_run, allowed);
}

static void set_bare_hands_run(const void *p)
{
    S.bare_hands = !!*(const int *)p;
}

void xbox_vr_set_bare_hands(int bare)
{
    VR_DEVICE_RUN(set_bare_hands_run, bare);
}

static void set_scope_muzzle_run(const void *p)
{
    const VrSetArgs *a = (const VrSetArgs *)p;

    S.muzzle_set = a->i[0];
    S.muzzle[0] = a->f[0];
    S.muzzle[1] = a->f[1];
    S.muzzle[2] = a->f[2];
}

void xbox_vr_set_scope_muzzle(int set, float x, float y, float z)
{
    VrSetArgs a;

    memset(&a, 0, sizeof a);
    a.i[0] = set;
    a.f[0] = x;
    a.f[1] = y;
    a.f[2] = z;
    VR_DEVICE_RUN(set_scope_muzzle_run, a);
}

int xbox_vr_shot_spread(void)
{
    return S.spread;
}

int xbox_vr_gun_sway(void) { return S.gun_sway; }
int xbox_vr_arm_sway(void) { return S.arm_sway; }

int xbox_vr_punch_motion(void)
{
    return S.punch && !S.menu_open && S.mode == XBOX_VR_MODE_STEREO;
}

int xbox_vr_gun_melee(void)
{
    return S.gun_melee && xbox_vr_punch_motion();
}

int xbox_vr_take_punch(void)
{
    int h = S.punch_hand;

    S.punch_hand = 0;
    if (!h || !S.punch || S.menu_open || S.title_menu || S.now - S.punch_at > 0.25)
        return 0;
    return h;                           /* XBOX_VR_HAND_LEFT + 1 or XBOX_VR_HAND_RIGHT + 1 */
}

int xbox_vr_take_swing(void)
{
    int h = S.swing_hand;

    S.swing_hand = 0;
    if (!h || !S.punch || S.menu_open || S.title_menu || S.now - S.swing_at > 0.25)
        return 0;
    return h;
}

void xbox_vr_turn_stick(float *x, float *y)
{
    int gun = S.left_handed ? 0 : 1;
    *x = *y = 0.0f;
    if (!S.active || S.mode != XBOX_VR_MODE_STEREO || S.menu_open || S.title_menu ||
        S.open || (S.c.stick_click[0] && S.c.stick_click[1]))
        return;
    *x = S.c.stick_x[gun];
    *y = S.c.stick_y[gun];
}

float xbox_vr_scope_stick(void)
{
    int gun = S.left_handed ? 0 : 1;
    float y;

    int on = xbox_D3D8DeviceSide() ? S.scope_on : T.scope_on;
    int sight = xbox_D3D8DeviceSide() ? S.sight : T.sight;

    if (!on || S.menu_open || sight == XBOX_VR_SIGHT_DOT)
        return 0.0f;                    /* a dot sight does not zoom */
    y = S.c.stick_y[gun];
    return y > 0.25f || y < -0.25f ? y : 0.0f;
}

int xbox_vr_scope_layer(void)
{
    read_settings();
    return S.scope_layer;
}

typedef struct VrMountedSight {
    int on;
    float yaw, pitch;
} VrMountedSight;
static VrMountedSight mounted_sight;

static void mounted_sight_run(const void *p)
{
    mounted_sight = *(const VrMountedSight *)p;
}

void xbox_vr_set_mounted_sight(int on, float yaw, float pitch)
{
    VrMountedSight a = { on, yaw, pitch };
    VR_DEVICE_RUN(mounted_sight_run, a);
}

void vr_core_scope_view(VrScopeView *out)
{
    memset(out, 0, sizeof *out);
    if (mounted_sight.on && S.active && S.v.valid && !S.menu_open && !S.title_menu &&
        S.mode == XBOX_VR_MODE_STEREO) {
        /* Same far-field dot as the reflex sight, fixed in tracking space.
         * The headset can move freely without steering it. */
        out->mounted = out->on = 1;
        out->sight = XBOX_VR_SIGHT_DOT;
        out->lens.q = q_mul(q_mul(S.body.q, q_from_yaw(mounted_sight.yaw)),
                            q_axis_angle(v3(1, 0, 0), mounted_sight.pitch));
        return;
    }
    out->on = S.scope_vis;
    out->lens = S.scope_lens;
    out->size = (float)S.scope_size;
    out->sight = S.sight;
}

/* GUN ANGLE (the GUN page): the controller's own aim points up when the
 * wrist is held straight, more for some hands and seats than others, so the
 * gun can be tipped in the hand, up or down, about the grip. It goes into
 * the hands' aim itself, once for each new view and before anything reads
 * it, so the gun, its shots, its laser and its scope stay one line.
 * Only while guns are in the hands: the virtual screen's pointer, the VR
 * menu's (which finds the controllers itself) and bare fists keep the
 * controller's aim, and what goes by the arm rather than the gun (the wrist
 * HUD, FLICK RELOAD) takes it from aim_untipped. */
static void angle_apply(void)
{
    int h;

    for (h = 0; h < 2; h++) {
        VrQ was = S.v.aim[h].q, now;
        VrV3 g = S.v.grip[h].p;

        S.aim_tip[h] = 0.0;
        if (S.gun_angle == 0.0 || S.bare_hands || S.mode != XBOX_VR_MODE_STEREO || !S.v.hand_valid[h])
            continue;
        now = q_norm(q_mul(was, q_axis_angle(v3(1, 0, 0), S.gun_angle * M_PI / 180.0)));
        S.v.aim[h].q = now;
        S.v.aim[h].p = v3_add(g, q_rotate(q_mul(now, q_conj(was)), v3_sub(S.v.aim[h].p, g)));
        S.aim_tip[h] = S.gun_angle;
    }
}

/* A hand's aim without GUN ANGLE. Through two hands the gun points along
 * them, with no angle in it to take out (steady_apply). */
static VrQ aim_untipped(int hand)
{
    if (S.aim_tip[hand] == 0.0)
        return S.v.aim[hand].q;
    return q_norm(q_mul(S.v.aim[hand].q, q_axis_angle(v3(1, 0, 0), -S.aim_tip[hand] * M_PI / 180.0)));
}

/* Two hands on a rifle (the GUN page's TWO HANDS): the off hand's grip held
 * on the gun, ahead of the gun hand near its barrel, and the gun points
 * from the gun hand through the off hand, the way a rifle is steadied.
 * Everything that follows the gun's aim (its model, its shots, the scope)
 * takes it. Not while the off hand holds a gun of its own. */
static void steady_apply(void)
{
    int gun = S.left_handed ? 0 : 1, off = gun ^ 1;
    VrV3 g, o, f, d, dn, ax;
    double along, side, s, c;

    S.off_near = 0;
    if (!S.two_hand || S.mode != XBOX_VR_MODE_STEREO || !S.v.hand_valid[0] || !S.v.hand_valid[1] ||
        S.two_guns_prev || S.menu_open) {
        S.steady = 0;
        return;
    }
    g = S.v.grip[gun].p;
    o = S.v.grip[off].p;
    f = q_rotate(S.v.aim[gun].q, v3(0, 0, -1));
    d = v3_sub(o, g);
    along = v3_dot(d, f);
    side = v3_len(v3_sub(d, v3_scale(f, along)));
    S.off_near = along > 0.06 && along < 0.8 && side < 0.2;
    if (S.c.squeeze[off] < 0.6f)
        S.steady = 0;
    else if (!S.steady && S.off_near)
        S.steady = 1;
    if (!S.steady || along < 0.05)
        return;
    dn = v3_norm(d);
    ax = v3_cross(f, dn);
    s = v3_len(ax);
    c = v3_dot(f, dn);
    if (s < 1e-6)
        return;
    S.v.aim[gun].q = q_norm(q_mul(q_axis_angle(v3_scale(ax, 1.0 / s), atan2(s, c)), S.v.aim[gun].q));
    S.aim_tip[gun] = 0.0;
}

/* ── holding the breath ─────────────────────────────────────────────────
 *
 * With a scope up, the gun hand's stick clicked and held in (the VR menu
 * is both sticks: the other stick not held) holds the breath: for up to
 * BREATH_HOLD_S, or until the stick is let go, the gun's aim -- and so its
 * model, its shots and the scope's view -- follows the hand through a slow
 * filter that takes out the hand's tremor, which the scope magnifies as
 * much as it zooms; a deliberate turn is still followed, faster the further
 * it goes. Both hands feel a heartbeat, two a second. Then breath_rest
 * seconds before the next (a faint tick if tried sooner), and the aim eases
 * back to the hand. Made for the sniper rifle. */
static void haptic(int hand, float amp, float sec, float freq);

#define BREATH_HOLD_S   3.0
#define BREATH_BEAT_S   0.5             /* two heartbeats a second */
#define BREATH_DUB_S    0.15            /* the second sound of each */
#define BREATH_TAU_S    0.40            /* the filter's time constant, held still */
#define BREATH_EASE_S   0.25            /* back to the hand after */
#define BREATH_GRACE_S  0.30            /* the other stick this soon after: the menu, no breath spent */

static void breath_end(int spent)
{
    if (!S.breath_on)
        return;
    S.breath_on = 0;
    S.breath_out = S.now > 0.0 ? S.now : 1e-6;
    if (spent)
        S.breath_ready = S.now + S.breath_rest;
    fprintf(stderr, "[VR] hold breath: out after %.1f s%s\n", S.now - S.breath_at,
            spent ? "" : " (the VR menu: not spent)");
}

/* Each controls update: the heartbeat, and the end of a breath. */
static void breath_tick(void)
{
    int gun = S.left_handed ? 0 : 1, h;

    if (!S.breath_on)
        return;
    if (S.menu_open || (S.c.stick_click[0] && S.c.stick_click[1])) {
        breath_end(S.now - S.breath_at > BREATH_GRACE_S);
        return;
    }
    if (!S.c.stick_click[gun] || !S.scope_on || S.mode != XBOX_VR_MODE_STEREO || S.breath_rest <= 0 ||
        S.now - S.breath_at >= BREATH_HOLD_S) {
        breath_end(1);
        return;
    }
    if (S.breath_dub > 0.0 && S.now >= S.breath_dub) {
        S.breath_dub = 0.0;
        for (h = 0; h < 2; h++)
            haptic(h, 0.3f, 0.04f, 0.0f);
    }
    if (S.now >= S.breath_beat) {
        for (h = 0; h < 2; h++)
            haptic(h, 0.6f, 0.05f, 0.0f);
        S.breath_dub = S.breath_beat + BREATH_DUB_S;
        S.breath_beat += BREATH_BEAT_S;
    }
}

/* The gun hand's stick pressed in play: a breath, if one is ready. */
static void breath_try(const VrControls *c)
{
    int gun = S.left_handed ? 0 : 1;

    if (S.breath_on || S.breath_rest <= 0 || !c->stick_click[gun] || S.prev.stick_click[gun] ||
        c->stick_click[gun ^ 1] || !S.scope_on || !S.scope_layer)
        return;
    if (S.now < S.breath_ready) {
        haptic(gun, 0.15f, 0.02f, 0.0f);   /* not yet */
        return;
    }
    S.breath_on = 1;
    S.breath_at = S.now;
    S.breath_beat = S.now;
    S.breath_dub = 0.0;
    S.breath_out = 0.0;
    S.breath_q_set = 0;
    fprintf(stderr, "[VR] hold breath: in (%d s rest after)\n", S.breath_rest);
}

/* Each views update: the gun's aim steadied while the breath is held, and
 * eased back to the hand after. */
static void breath_apply(void)
{
    int gun = S.left_handed ? 0 : 1;
    double dt, tau, ang, s, k, deg;
    VrQ raw, d;
    VrV3 ax;

    if (!S.v.hand_valid[gun] || (!S.breath_on && !(S.breath_out > 0.0 && S.now - S.breath_out < BREATH_EASE_S))) {
        S.breath_q_set = 0;
        if (!S.breath_on)
            S.breath_out = 0.0;
        return;
    }
    raw = S.v.aim[gun].q;
    if (!S.breath_q_set) {
        S.breath_q = raw;
        S.breath_q_set = 1;
        S.breath_last = S.now;
        return;
    }
    dt = S.now - S.breath_last;
    S.breath_last = S.now;
    if (dt < 0.0) dt = 0.0;
    if (dt > 0.1) dt = 0.1;
    d = q_mul(raw, q_conj(S.breath_q));     /* from the steadied aim to the hand's */
    if (d.w < 0.0) { d.x = -d.x; d.y = -d.y; d.z = -d.z; d.w = -d.w; }
    s = sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
    ang = 2.0 * atan2(s, d.w);
    deg = ang * 180.0 / M_PI;
    tau = BREATH_TAU_S;
    if (deg > 2.0)
        tau *= 2.0 / deg;                   /* a deliberate turn: followed */
    if (!S.breath_on)
        tau *= 1.0 - (S.now - S.breath_out) / BREATH_EASE_S;
    k = tau > 1e-3 ? (dt > 0.0 ? 1.0 - exp(-dt / tau) : 0.0) : 1.0;
    if (s > 1e-9) {
        ax = v3(d.x / s, d.y / s, d.z / s);
        S.breath_q = q_norm(q_mul(q_axis_angle(ax, ang * k), S.breath_q));
    }
    S.v.aim[gun].q = S.breath_q;
}

static void crouch_update(void);
static void wrist_update(void);

void vr_core_set_views(const VrViews *v)
{
    read_settings();
    /* Immediately widen on a fast turn (quaternion half-angle > 2 deg)
     * or tracking loss. Only tighten again after a run of stable poses. */
    VrQ a = S.v.head.q, b = v->head.q;
    if (!S.v.valid || !v->valid || fabs(a.x*b.x + a.y*b.y + a.z*b.z + a.w*b.w) < 0.999391)
        S.cull_safe = 0;
    S.cull_checked = 0;
    S.v = *v;
    if (v->valid) {
        /* 3D SOUND's tilt (xbox_vr_ears): the head's roll about where it
         * faces, from how far its right side has risen against its top. */
        VrV3 rt = q_rotate(v->head.q, v3(1, 0, 0)), up = q_rotate(v->head.q, v3(0, 1, 0));
        if (fabs(rt.y) + fabs(up.y) > 1e-3)
            S.ear_roll = (float)atan2(rt.y, up.y);
    }
    angle_apply();
    steady_apply();
    breath_apply();
    if (v->valid && !S.have_body)
        vr_core_recenter();
    screen_place();
    crouch_update();
    wrist_update();
    S.cam_from_head = S.cam_from_head_next;
    update_camera();
    scope_update();
}

static int bound(int control) { return S.bind[control]; }
static int crouch_swapped(void);            /* SWAP CROUCH AND USE (below, with RESET CONTROLS) */
static void crouch_swap_set(int on);

/* X and Y (their defaults, not the player's) never press what A or B now
 * press for the title: a profile with the next weapon on the pad's B had
 * the left Y pressing it too. Such a one takes a button none of the four
 * presses. A title's own choice for X or Y counts as the default here, and
 * a title's "none" stays none (TS2 gives the left Y its own use). */
static void binds_unshare(void)
{
    static const int spare[] = { B_RIGHT, B_Y, B_X, B_A, B_B, B_LEFT, B_UP, B_DOWN };
    static const int xy[2] = { C_X, C_Y };
    int j, k;

    for (j = 0; j < 2; j++) {
        int c = xy[j];
        if (S.bind_set[c])
            continue;
        S.bind[c] = S.title_bind[c] >= 0 ? S.title_bind[c] : k_controls[c].def;
        if (S.bind[c] == B_NONE)
            continue;
        if (S.bind[c] != S.bind[C_A_TAP] && S.bind[c] != S.bind[C_B])
            continue;
        for (k = 0; k < (int)(sizeof spare / sizeof spare[0]); k++) {
            int b = spare[k];
            if (b != S.bind[C_A_TAP] && b != S.bind[C_B] && b != S.bind[C_X] && b != S.bind[C_Y])
                break;
        }
        if (k < (int)(sizeof spare / sizeof spare[0])) {
            int was = S.bind[c];
            S.bind[c] = spare[k];
            fprintf(stderr, "[VR] %s moved to %s: A or B has %s\n", k_controls[c].key,
                    k_bind_names[spare[k]], k_bind_names[was]);
        }
    }
}

/* The title's own default for a control (xbox_vr.h): taken unless the
 * player's settings name that control's button. */
int xbox_vr_title_bind(const char *control, const char *button)
{
    int i, k;

    read_settings();
    if (!control || !button)
        return 0;
    for (i = 0; i < C_COUNT; i++) {
        if (strcmp(k_controls[i].key, control) != 0)
            continue;
        for (k = 0; k < B_COUNT; k++)
            if (!strcmp(button, k_bind_names[k]))
                S.title_bind[i] = k;
        if (S.bind_set[i])
            return 0;
        for (k = 0; k < B_COUNT; k++)
            if (!strcmp(button, k_bind_names[k])) {
                if (S.bind[i] != k)
                    fprintf(stderr, "[VR] %s is the title's %s\n", control, button);
                S.bind[i] = k;
                binds_unshare();
                return 1;
            }
    }
    return 0;
}

static void press(int b)
{
    switch (b) {
    case B_A:      S.analog[0] = 0xFF; break;
    case B_B:      S.analog[1] = 0xFF; break;
    case B_X:      S.analog[2] = 0xFF; break;
    case B_Y:      S.analog[3] = 0xFF; break;
    case B_BLACK:  S.analog[4] = 0xFF; break;
    case B_WHITE:  S.analog[5] = 0xFF; break;
    case B_LT:     S.analog[6] = 0xFF; break;
    case B_RT:     S.analog[7] = 0xFF; break;
    case B_START:  S.buttons |= 0x0010; break;
    case B_BACK:   S.buttons |= 0x0020; break;
    case B_LTHUMB: S.buttons |= 0x0040; break;
    case B_RTHUMB: S.buttons |= 0x0080; break;
    case B_UP:     S.buttons |= 0x0001; break;
    case B_DOWN:   S.buttons |= 0x0002; break;
    case B_LEFT:   S.buttons |= 0x0004; break;
    case B_RIGHT:  S.buttons |= 0x0008; break;
    default: break;
    }
}

static int16_t axis(float v)
{
    double a = v;
    if (a > -STICK_DEAD && a < STICK_DEAD)
        return 0;
    a = a > 1 ? 1 : a < -1 ? -1 : a;
    return (int16_t)(a * 32767.0);
}

static uint8_t trig(float v)
{
    return v < 0.05f ? 0 : v > 1.0f ? 255 : (uint8_t)(v * 255.0f);
}

/* ── the wheel ─────────────────────────────────────────────────────────── */

static void wheel_index(void)
{
    int i, k;

    memset(S.n, 0, sizeof S.n);
    for (i = 0; i < S.nitems; i++) {
        k = S.items[i].kind;
        if (k < 0 || k >= XBOX_VR_WHEEL_KINDS)
            k = XBOX_VR_WHEEL_GADGETS;
        S.order[k][S.n[k]++] = i;
    }
}

static void haptic(int hand, float amp, float sec, float freq)
{
    int k, at = 0;
    double now = S.now, ea = 0.0;

    if (hand < 0 || hand > 1 || !(amp > 0.0f) || !(sec > 0.0f))
        return;
    /* A free voice, else the one ending first (one not started yet ends a
     * length after now). */
    for (k = 0; k < 6; k++) {
        double e = S.hap[hand].v[k].start < 0.0 ? now + S.hap[hand].v[k].end : S.hap[hand].v[k].end;
        if (e <= now) {
            at = k;
            break;
        }
        if (k == 0 || e < ea) {
            at = k;
            ea = e;
        }
    }
    /* Started by the next take, on its clock: S.now here may be a whole
     * title frame old (the game ticks after the frame's input set it), and a
     * pulse shorter than that would never be felt. */
    S.hap[hand].v[at].amp = amp;
    S.hap[hand].v[at].freq = freq;
    S.hap[hand].v[at].start = -1.0;
    S.hap[hand].v[at].end = sec;            /* its length, until started */
}

void xbox_vr_wheel_set_pinned(int id)
{
    S.pinned = id;
    S.pinned_set = id >= 0;
}

/* The hand wheel (in place of the GoldenEye-inspired wheel, the design as
 * in Half-Life: Alyx and the HL2 VR mod): the weapons in the title's own
 * order, so each keeps its direction while the same ones are owned; the
 * pinned one (TimeSplitters 2's Unarmed) always at the bottom; eight wedges
 * round the middle, and eight more round those when there are more. It
 * opens round the gun hand, facing the head as it is then, and stays where
 * it opened. */
static void ring_open(void)
{
    static const int inner_pinned[7] = { 0, 1, 2, 3, 5, 6, 7 };
    int slots[VR_RING_SLOTS], ns = 0, i, k, pin = -1;
    VrV3 head = S.v.head.p, at, z, up = v3(0, 1, 0);

    for (k = 0; k < VR_RING_SLOTS; k++)
        S.ring_item[k] = -1;
    if (S.pinned_set)
        for (i = 0; i < S.nitems && pin < 0; i++)
            if (S.items[i].id == S.pinned)
                pin = i;
    if (pin >= 0) {
        S.ring_item[4] = pin;
        for (k = 0; k < 7; k++)
            slots[ns++] = inner_pinned[k];
    } else {
        for (k = 0; k < 8; k++)
            slots[ns++] = k;
    }
    for (k = 8; k < VR_RING_SLOTS; k++)
        slots[ns++] = k;
    for (i = 0, k = 0; i < S.nitems && k < ns; i++)
        if (i != pin)
            S.ring_item[slots[k++]] = i;
    S.ring_outer = 0;
    for (k = 8; k < VR_RING_SLOTS; k++)
        if (S.ring_item[k] >= 0)
            S.ring_outer = 1;
    for (k = 0; k < VR_RING_SLOTS; k++)
        S.ring_id[k] = S.ring_item[k] >= 0 ? S.items[S.ring_item[k]].id : -1;
    if (S.nitems - (pin >= 0) > ns)
        fprintf(stderr, "[VR] hand wheel: %d weapons, room for %d\n", S.nitems, ns + (pin >= 0));
    S.ring_sel = -1;
    /* Round the gun hand as it is; a little ahead of the head if it is not
     * tracked (the off hand's stick picks then). */
    if (S.v.hand_valid[S.hand]) {
        at = S.v.grip[S.hand].p;
    } else {
        VrV3 f = q_rotate(S.v.head.q, v3(0, 0, -1));
        at = v3_add(head, v3_add(v3_scale(f, 0.45), v3(0, -0.15, 0)));
    }
    S.ring_o = at;
    S.ring_head = head;
    /* Its plane's right and up as the panel is drawn (vr_openxr.c facing):
     * z towards the eye, x = up x z, y = z x x. */
    z = v3_norm(v3_sub(head, at));
    S.ring_x = v3_norm(v3_cross(up, z));
    if (v3_len(S.ring_x) < 1e-6)
        S.ring_x = v3(1, 0, 0);
    S.ring_y = v3_cross(z, S.ring_x);
}

/* The slot the gun hand is in: by how far it is from the middle in the
 * ring's plane (the middle; the inner ring; the outer, when it has any)
 * and which way (clockwise from the top), each with some hysteresis. An
 * empty wedge keeps what was picked. The gun hand not tracked: the off
 * hand's stick points at the inner ring's wedges instead. */
static void ring_point(const VrControls *c, int off)
{
    int want = S.ring_sel, outer, w;
    double x, y, r, deg;

    if (S.v.hand_valid[S.hand]) {
        VrV3 d = v3_sub(S.v.grip[S.hand].p, S.ring_o);
        x = v3_dot(d, S.ring_x);
        y = v3_dot(d, S.ring_y);
        r = sqrt(x * x + y * y);
        if (r < RING_MIDDLE_M + (S.ring_sel < 0 ? RING_HYST_M : -RING_HYST_M)) {
            want = -1;
            goto picked;
        }
        outer = S.ring_outer && r > RING_OUTER_M + (S.ring_sel >= 8 ? -RING_HYST_M : RING_HYST_M);
    } else {
        x = c->stick_x[off];
        y = c->stick_y[off];
        if (sqrt(x * x + y * y) < WHEEL_DEAD)
            return;
        outer = 0;
    }
    deg = atan2(x, y) * 180.0 / M_PI;
    if (deg < 0.0)
        deg += 360.0;
    w = (int)floor(deg / 45.0 + 0.5) % 8;
    if (S.ring_sel >= 0 && (S.ring_sel >= 8) == outer) {
        double centre = (S.ring_sel % 8) * 45.0, dd = fabs(fmod(deg - centre + 540.0, 360.0) - 180.0);
        if (dd <= 22.5 + WHEEL_HYST_DEG)
            w = S.ring_sel % 8;
    }
    want = (outer ? 8 : 0) + w;
    if (S.ring_item[want] < 0)
        want = S.ring_sel;
picked:
    if (want == S.ring_sel)
        return;
    S.ring_sel = want;
    if (want >= 0)
        haptic(S.hand, 0.25f, 0.02f, 200.0f);
}

static void wheel_open(void)
{
    S.open = 1;
    S.hand = S.left_handed ? XBOX_VR_HAND_LEFT : XBOX_VR_HAND_RIGHT;
    S.ring = 1;
    ring_open();
    haptic(S.hand, 0.3f, 0.03f, 160.0f);
}

static void wheel_close(int take)
{
    int it = -1;

    /* The weapon picked, unless it is the one held (the middle is no
     * change). */
    if (S.ring && S.ring_sel >= 0 && S.ring_sel < VR_RING_SLOTS)
        it = S.ring_item[S.ring_sel];
    if (take && it >= 0 && it < S.nitems && S.items[it].id != S.current_id) {
        S.choice = S.items[it].id;
        haptic(S.hand, 0.6f, 0.05f, 220.0f);
    }
    S.open = 0;
    S.ring = 0;
    S.fire_lock = 1;
}

int vr_core_ring_pose(VrV3 *middle, VrV3 *head, float *size)
{
    if (!S.open || !S.ring)
        return 0;
    *middle = S.ring_o;
    *head = S.ring_head;
    *size = VR_RING_PANEL_M;
    return 1;
}

/* ── the controllers -> the pad ───────────────────────────────────────── */

/* ── the VR menu ──────────────────────────────────────────────────────────
 *
 * Both sticks clicked opens it (and closes it); the runtime holds the title
 * while it is open, so the game is paused. It has pages: the first row of
 * each picks the page (left and right; the grips flip pages from any row).
 * Either stick up and down picks a row, left and right changes its value,
 * A or a trigger acts on it, B closes. What it changes lasts for the
 * session, and each change is logged.
 *
 * The DEVELOPER page has the button test: every control pressed is named,
 * with its OpenXR path, the pad button it presses, that button's id and
 * what that does in the game (xbox_vr_title_action), until one is held for
 * TEST_HOLD_S. */
#define TEST_HOLD_S 1.5

/* P_TITLE2 to P_TITLE4 are more pages of the title's, each shown only
 * once the title names it (xbox_vr_title_page_at). The tabs go in this
 * order, in three groups (a heading on the rail above each): SETUP (setting
 * up VR), GAME (the game's own pages) and INFO (ABOUT, and DEVELOPER
 * (P_TESTS), shown only with vr_dev_menu=1). The old GENERAL page was split
 * into COMFORT, CONTROLS, AUDIO and MENU & SCREEN; its RECENTRE and QUIT,
 * with RESUME, are on every page now, in the panel's top bar. A
 * page's lock is a bit by this order (vr_page_locks2; page_locks_from_old). */
enum { P_GAME, P_CONTROLS, P_GUN, P_HUD, P_PERF, P_AUDIO, P_SCREEN, P_PLAY, P_TITLE, P_TITLE2, P_TITLE3,
       P_TITLE4, P_NET, P_SAVES, P_ABOUT, P_TESTS, P_COUNT };
static const char *const k_page_names[P_COUNT] = {
    [P_GAME] = "Comfort", [P_CONTROLS] = "Controls", [P_GUN] = "Weapons", [P_HUD] = "HUD",
    [P_PERF] = "Graphics", [P_AUDIO] = "Audio", [P_SCREEN] = "Menu & screen",
    [P_PLAY] = "Rules", [P_TITLE] = "Extras", [P_TITLE2] = "Extras 2", [P_TITLE3] = "Extras 3",
    [P_TITLE4] = "Extras 4", [P_NET] = "Network", [P_SAVES] = "Saves", [P_ABOUT] = "About",
    [P_TESTS] = "Developer"
};
static const char *const k_group_names[3] = { "SETUP", "GAME", "INFO" };
/* The group a page's tab is in: a heading on the rail above the first of each. */
static int page_group(int p)
{
    return p == P_TESTS || p == P_ABOUT ? 2 : p >= P_PLAY ? 1 : 0;
}

/* The pages' locks as kept before the pages were split (vr_page_locks: a bit
 * by the old order, GENERAL GUN HUD GRAPHICS GAMEPLAY EXTRAS x4 NETWORK
 * SAVES ABOUT DEVELOPER) in this order: GENERAL's lock on each page it
 * became. */
static unsigned page_locks_from_old(unsigned old)
{
    static const int k_old[13][4] = {
        { P_GAME, P_CONTROLS, P_AUDIO, P_SCREEN }, { P_GUN, -1, -1, -1 }, { P_HUD, -1, -1, -1 },
        { P_PERF, -1, -1, -1 }, { P_PLAY, -1, -1, -1 }, { P_TITLE, -1, -1, -1 }, { P_TITLE2, -1, -1, -1 },
        { P_TITLE3, -1, -1, -1 }, { P_TITLE4, -1, -1, -1 }, { P_NET, -1, -1, -1 }, { P_SAVES, -1, -1, -1 },
        { P_ABOUT, -1, -1, -1 }, { P_TESTS, -1, -1, -1 }
    };
    unsigned out = 0;
    int b, k;

    for (b = 0; b < 13; b++)
        if ((old >> b) & 1u)
            for (k = 0; k < 4; k++)
                if (k_old[b][k] >= 0)
                    out |= 1u << k_old[b][k];
    return out;
}

/* What this build is, in a line: the panel's foot, on every page. The
 * release's name and whose it is ("... by ..."), its version, the commit it
 * was built from and when, as its builder stamped them
 * (config/recomp_build.c); "" for a build nobody stamped. */
static void build_line(char *out, size_t n)
{
    const char *name = recomp_build_name(), *by = recomp_build_by(), *ver = recomp_build_version();
    const char *commit = recomp_build_commit(), *date = recomp_build_date();
    size_t k = 0;

    out[0] = 0;
    if (!n)
        return;
#define PART(sep, s) do { if ((s)[0] && k < n) \
        k += (size_t)snprintf(out + k, n - k, "%s%s", k ? (sep) : "", (s)); } while (0)
    PART("", name);
    if (k && by[0])
        PART(" by ", by);
    PART("  -  ", ver);
    PART("  -  ", commit);
    PART("  -  ", date);
#undef PART
}
/* The title's own pages (xbox_vr_title_page_at): their names and lines,
 * once given. */
/* A fifth, in the same rows, is the toolkit's own: NETWORK (vr_net.c,
 * VR_NET_PAGE), shown once a title with System Link asks for it
 * (xbox_vr_network_page). */
#define TITLE_PAGES 5
/* ... and what it asks to be called (vr_core_set_net_hooks). */
static void (*g_net_tick)(void), (*g_net_closed)(void), (*g_net_kept)(void);
static int (*g_net_live)(void);
static char g_title_page[TITLE_PAGES][14], g_title_page_about[TITLE_PAGES][120];

static int title_page_of(int p)
{
    return p == P_TITLE ? 0 : p == P_TITLE2 ? 1 : p == P_TITLE3 ? 2 : p == P_TITLE4 ? 3 :
           p == P_NET ? VR_NET_PAGE : -1;
}

static const char *page_name(int p)
{
    int k = title_page_of(p);
    return k >= 0 && g_title_page[k][0] ? g_title_page[k] : k_page_names[p];
}

/* Whether a page has a tab: the title's pages only once named; DEVELOPER
 * only with vr_dev_menu=1. */
static int page_shown(int p)
{
    return p >= 0 && p < P_COUNT && (p != P_TESTS || S.dev_menu) && (p != P_TITLE || g_title_page[0][0]) &&
           (p != P_TITLE2 || g_title_page[1][0]) &&
           (p != P_TITLE3 || g_title_page[2][0]) && (p != P_TITLE4 || g_title_page[3][0]) &&
           (p != P_NET || g_title_page[VR_NET_PAGE][0]);
}

/* PAGE LOCK: the page shown is locked. */
static int page_locked(void)
{
    return S.menu_page >= 0 && S.menu_page < P_COUNT && ((S.page_locks >> S.menu_page) & 1u);
}

/* PAGE DEFAULTS' last press: when, on which page, and how many rows it
 * changed (shown on its button for a few seconds). */
static double g_defaults_at = -100.0;
static int g_defaults_page = -1, g_defaults_n;

/* The tabs as the last view listed them: which page each is. */
static int g_tab_page[VR_MENU_TABS], g_ntab;

/* The GRAPHICS page's LOOK presets: brightness, contrast, colour, gamma, warmth.
 * BRIGHT lifts the dark (the levels are dim in a headset); CUSTOM is
 * whatever was set by hand. */
enum { VIS_CUSTOM = 6, VIS_PRESETS = 7 };
static const struct { const char *name; double b, c, s, g, w; } k_vis[VIS_PRESETS] = {
    { "Default",   1.00, 1.00, 1.00, 1.00,  0.00 },
    { "Bright",    1.10, 1.00, 1.00, 1.30,  0.00 },
    { "Vivid",     1.00, 1.12, 1.35, 1.00,  0.00 },
    { "Cinematic", 0.95, 1.12, 0.85, 0.95,  0.12 },
    { "Warm",      1.00, 1.00, 1.05, 1.00,  0.25 },
    { "Cool",      1.00, 1.00, 1.00, 1.00, -0.25 },
    { "Custom",    1.00, 1.00, 1.00, 1.00,  0.00 },
};

/* The rows the title's pages and the NETWORK page may hold between them:
 * MapMaker's page has 50, and OPTIONS and NETWORK came after.
 * A row there is no room for is named in the log (title_opt_add). */
#define TITLE_OPTS 192

/* A page's rows. I_INFO + q is a Touch control's line (shown, not picked).
 * The rows that are shown and not picked come after the title's: they were
 * at 190 to 199 with the title's from 100, which left the title 90 rows and
 * gave the 91st the PERFORMANCE page's "GPU / frames" for a label (seen in
 * the menu's preview once OPTIONS and NETWORK were both in). */
enum {
    I_PAGE, I_RESUME, I_RECENTRE, I_SNAP, I_TURN_SPEED, I_HUD_DIST, I_SHOT, I_QUIT,
    I_GUN_SCALE, I_GUN_FWD, I_GUN_UP, I_GUN_RIGHT, I_GUN_ANGLE, I_BUTTON_TEST, I_LOOSE_2D, I_GLOW_DIST,
    I_EYE_RES, I_REFRESH, I_SPACEWARP, I_DYNRES, I_CPU, I_GPU, I_SUPERSAMPLE, I_SHARPEN, I_ANISO, I_FOVEATION, I_GLOWS, I_OWN_LIGHTS, I_LIGHT_POOLS, I_LIGHT_SHADOWS, I_AO, I_LIGHTS_HALF, I_RENDER_THREAD, I_DEVICE_THREAD, I_RESET_BINDS,
    I_HIDE_PIECE, I_SCOPE_SIZE, I_SCOPE_UP, I_SCOPE_BACK, I_SPREAD,
    I_TWO_HAND, I_BREATH, I_LASER, I_FLICK, I_PUNCH, I_GUN_MELEE, I_GUN_SWAY, I_ARM_SWAY, I_VIGNETTE,
    I_VIS_PRESET, I_VIS_BRIGHT, I_VIS_CONTRAST, I_VIS_COLOUR, I_VIS_GAMMA, I_VIS_WARMTH, I_HAZE,
    I_MSAA, I_GUN_AMMO,
    I_PERF_PRESET, I_PERF_SLOT, I_PERF_LOAD, I_PERF_SAVE, I_PERF_MEASURE,
    I_AMMO_SIZE, I_CROUCH, I_CROUCH_DEPTH, I_HAPTICS,
    I_WRIST_MODE, I_WRIST_SIZE0, I_WRIST_SIZE1, I_WRIST_ALONG, I_WRIST_OUT, I_WRIST_SIDE,
    I_WRIST_LOWERED, I_WRIST_HAND0, I_WRIST_HAND1,
    I_SAVE_PICK, I_SAVE_DELETE, I_TRASH_PICK, I_TRASH_RESTORE, I_BACKUP_NOW, I_BACKUP_PICK,
    I_BACKUP_RESTORE,
    I_MENU_SHAPE, I_MENU_DIST, I_MENU_SIZE, I_STEPS,
    I_EARS,                            /* not shown: 3D sound has one setting (ears_setting) */
    I_ROOM,
    I_HAND, I_SCREEN_DIST, I_SCREEN_SIZE, I_ADVANCED, I_ADV_MORE, I_SW_MODE, I_HUD_LAYER,
    I_PAGE_LOCK, I_PAGE_DEFAULTS,      /* the two buttons at the top of every page */
    I_SWAP_CROUCH,                     /* SWAP CROUCH AND USE */
    I_OWN_END,                          /* past the menu's own rows */
    I_TITLE = 160,                     /* + a title option, TITLE_OPTS of them */
    I_PERF_EYES = I_TITLE + TITLE_OPTS, I_PERF_FPS, I_PERF_TIME, I_PERF_RATE, I_PLAY_NONE,   /* shown, not picked */
    I_SAVE_INFO, I_SAVES_HINT,
    I_ABOUT_NAME, I_ABOUT_BY, I_ABOUT_VERSION, I_ABOUT_COMMIT, I_ABOUT_BUILT,   /* ABOUT: this build */
    I_ABOUT_CRASH,                      /* ABOUT: the last run crashed (RECOMP_LAST_CRASH) */
    I_HEADER,
    I_INFO,                             /* + a Touch control */
    I_SEC_MORE = I_INFO + 16,           /* + a section: its "Show N more" (page_items) */
    I_SEC_MORE_END = I_SEC_MORE + 31,
    I_COLLECT_LOGS,                     /* ABOUT: the logs into one folder (vr_saves_collect_logs) */
    I_UPDATE                            /* ABOUT: the latest release from GitHub (vr_rt_update) */
};
/* The menu's own rows end below the title's first: past it, a row of the
 * title's is taken for one of the menu's (its default did not come back). */
typedef char vr_own_rows_fit[I_OWN_END <= I_TITLE ? 1 : -1];

/* The GitHub project the title names in the foot ("github.com/<owner>/<repo>"),
 * as "<owner>/<repo>", or NULL: the UPDATE TO LATEST row's source. */
static const char *update_repo(void);

/* The Touch controls, as the button test names them. */
enum { Q_RTRIG, Q_LTRIG, Q_A, Q_B, Q_X, Q_Y, Q_RGRIP, Q_LGRIP, Q_RCLICK, Q_LCLICK, Q_MENU, Q_COUNT };
static const struct { const char *name, *path; } k_touch[Q_COUNT] = {
    { "R TRIGGER", "RIGHT/INPUT/TRIGGER/VALUE" },
    { "L TRIGGER", "LEFT/INPUT/TRIGGER/VALUE" },
    { "A",         "RIGHT/INPUT/A/CLICK" },
    { "B",         "RIGHT/INPUT/B/CLICK" },
    { "X",         "LEFT/INPUT/X/CLICK" },
    { "Y",         "LEFT/INPUT/Y/CLICK" },
    { "R GRIP",    "RIGHT/INPUT/SQUEEZE/VALUE" },
    { "L GRIP",    "LEFT/INPUT/SQUEEZE/VALUE" },
    { "R STICK",   "RIGHT/INPUT/THUMBSTICK/CLICK" },
    { "L STICK",   "LEFT/INPUT/THUMBSTICK/CLICK" },
    { "MENU",      "LEFT/INPUT/MENU/CLICK" },
};

/* The Xbox pad's buttons, by B_*: their names, and their ids (the
 * digital buttons' bits, or the analog buttons' index). */
static const char *const k_pad_names[B_COUNT] = {
    "NOTHING", "A", "B", "X", "Y", "BLACK", "WHITE", "L TRIGGER", "R TRIGGER", "START",
    "BACK", "L STICK", "R STICK", "D-PAD UP", "D-PAD DOWN", "D-PAD LEFT", "D-PAD RIGHT"
};
static void pad_id(int b, char *out, size_t n)
{
    static const uint16_t bits[B_COUNT] = {
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0x0010, 0x0020, 0x0040, 0x0080, 0x0001, 0x0002, 0x0004, 0x0008
    };
    if (b >= B_A && b <= B_RT)
        snprintf(out, n, "ANALOG %d", b - B_A);
    else if (b > 0 && b < B_COUNT)
        snprintf(out, n, "BUTTON 0x%04X", bits[b]);
    else
        snprintf(out, n, "-");
}

/* What each pad button does in the game (xbox_vr_title_action). */
static char g_action[B_COUNT][16];

void xbox_vr_title_action(const char *button, const char *action)
{
    int k;

    if (!button) {
        memset(g_action, 0, sizeof g_action);
        return;
    }
    for (k = 1; k < B_COUNT; k++)
        if (!strcmp(button, k_bind_names[k])) {
            snprintf(g_action[k], sizeof g_action[k], "%s", action ? action : "");
            return;
        }
}

/* The title's own rows (xbox_vr_menu_option), on the DEVELOPER page; play 1 on
 * GAMEPLAY (xbox_vr_play_choice), 2 + k on the title's page k
 * (xbox_vr_page_*), PLAY_AT + p on the toolkit's page p (xbox_vr_page_*_at
 * with XBOX_VR_PAGE_GENERAL and the like: row_where). A row is a value (kind 0), or on a title's page a
 * button (1: each press counted in the title's *presses, its *text shown
 * beside it), a line of the title's text (2), or a picker (3: the title's
 * *text between arrows, each step left or right added to *presses). A
 * value is kept in vr_menu.conf unless it is the title's own setting
 * (nokeep: xbox_vr_page_choice_live), which the title keeps itself. */
static struct {
    char label[16];
    float *value;
    float lo, hi, step;
    const char *const *names;           /* a choice's (xbox_vr_menu_choice), or NULL */
    int nnames;
    int play;                           /* on the GAMEPLAY page (xbox_vr_play_choice) */
    const char *heading;                /* its heading there */
    int kind;                           /* 0 a value, 1 a button, 2 text, 3 a picker */
    int *presses;                       /* a button's: counted up when pressed */
    const char *text;                   /* a button's or a line's value, the title's */
    const float *frac;                  /* a progress bar's fill, 0..1, the title's */
    float own;                          /* what value points at when it is not a value */
    int nokeep;                         /* a value not kept in vr_menu.conf (the title keeps it) */
    const int *lock;                    /* out of use while *lock (xbox_vr_row_lock) ... */
    const char *lock_text;              /* ... and what it shows then */
    const char *help;                   /* what it does, its own (xbox_vr_row_help_at); NULL: by label */
    int stepper;                        /* a slider with a step button at each end (xbox_vr_page_number_at) */
    int adv;                            /* shown only with ADVANCED SETTINGS (xbox_vr_page_advanced) */
    const float *when;                  /* shown only while *when is when_eq (xbox_vr_page_shown_when) */
    float when_eq;
    float def;                          /* a kept value's own, as the title gave it (PAGE DEFAULTS) */
    char key[48];                       /* its name in vr_menu.conf (title_<label>, or the title's) */
} g_title_opt[TITLE_OPTS];
static int g_title_opts;
/* The names the title has given rows (xbox_vr_row_saved_as). */
static struct { const char *heading, *label, *key; } g_row_key[16];
static int g_row_keys;

static double clampd(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }

/* The VR menu's choices, kept between runs in vr_menu.conf in the user
 * folder (beside the settings file, which the launcher rewrites with its
 * own keys only): written when the menu closes after a change, read at
 * the start over the settings file. An environment variable still wins. */
#define STORE_MAX 256   /* the file holds 50 keys of the menu's, 10 controls and the title's rows:
                         * at 32 the title's, written last, were never read back */
static struct { char key[40], val[80]; } g_store[STORE_MAX];   /* a slot's 14 values in one */
static int g_store_n, g_store_loaded;

static int menu_store_path(char *out, size_t n)
{
    char dir[512];

    if (!recomp_config_user_dir(dir, sizeof dir) || !dir[0])
        return 0;
    snprintf(out, n, "%s/vr_menu.conf", dir);
    return 1;
}

/* A file restored via adb can be readable yet owned by shell. Create a
 * sibling as the game user and replace the directory entry only once the
 * complete file is on disk. A failed write leaves the last good file. */
static FILE *menu_write_begin(const char *path, char tmp[640])
{
#ifdef _WIN32
    tmp[0] = 0;
    return fopen(path, "w");
#else
    snprintf(tmp, 640, "%s.tmp.XXXXXX", path);
    int fd = mkstemp(tmp);
    if (fd < 0)
        return NULL;
#ifdef __ANDROID__
    /* Match the user folder's partition images. Android's ext_data_rw
     * group can back up the file through adb, only the game can write. */
    if (fchmod(fd, 0640))
        fprintf(stderr, "[VR] menu: settings remain private (%s)\n", strerror(errno));
#endif
    FILE *out = fdopen(fd, "w");
    if (!out) {
        int error = errno;
        close(fd);
        remove(tmp);
        errno = error;
    }
    return out;
#endif
}

static int menu_write_finish(FILE *out, const char *tmp, const char *path, int error)
{
    if (!error && (fflush(out) || ferror(out)))
        error = errno ? errno : EIO;
#ifndef _WIN32
    if (!error && fsync(fileno(out)))
        error = errno;
#endif
    if (fclose(out) && !error)
        error = errno ? errno : EIO;
    if (!error && *tmp && rename(tmp, path))
        error = errno;
    if (error) {
        if (*tmp)
            remove(tmp);
        errno = error;
        return 0;
    }
    return 1;
}

#ifndef _WIN32
/* Repair a read-only import byte for byte. At this point the title may
 * not have registered all its rows, so never serialize defaults here. */
static void menu_adopt_import(FILE *in, const char *path)
{
    char tmp[640], buf[4096];
    size_t n;
    int error = 0;
    if (access(path, W_OK) == 0) {
#ifdef __ANDROID__
        /* Also handle private files from the first atomic-save build. */
        struct stat st;
        int fd = fileno(in);
        if (fstat(fd, &st) == 0 && st.st_uid == geteuid() && S_ISREG(st.st_mode) &&
            (st.st_mode & 0777) == 0600 && fchmod(fd, 0640))
            fprintf(stderr, "[VR] menu: settings remain private (%s)\n", strerror(errno));
#endif
        return;
    }
    FILE *out = menu_write_begin(path, tmp);
    if (out) {
        while ((n = fread(buf, 1, sizeof buf, in)) != 0)
            if (fwrite(buf, 1, n, out) != n) {
                error = errno ? errno : EIO;
                break;
            }
        if (ferror(in))
            error = EIO;
        rewind(in);
        if (menu_write_finish(out, tmp, path, error)) {
            fprintf(stderr, "[VR] menu: imported read-only settings as a writable file: %s\n", path);
            return;
        }
    }
    fprintf(stderr, "[VR] menu: could not adopt %s: %s\n", path, strerror(errno));
}
#endif

/* Read once it can be: early in the start (Android) the user folder is not
 * known yet, and that first try once stood for the whole run, so nothing
 * kept was ever applied. Tried again until the file is read. Returns 1
 * when it is. */
static int menu_store_load(void)
{
    char path[600], line[192];
    FILE *fp;
    static char said[600];

    if (g_store_loaded)
        return 1;
    if (!menu_store_path(path, sizeof path))
        return 0;
    if (!(fp = fopen(path, "r"))) {
        if (strcmp(said, path) != 0) {
            snprintf(said, sizeof said, "%s", path);
            fprintf(stderr, "[VR] the VR menu's choices: none at %s yet\n", path);
        }
        return 0;
    }
#ifndef _WIN32
    menu_adopt_import(fp, path);
#endif
    g_store_loaded = 1;
    g_store_n = 0;
    while (fgets(line, sizeof line, fp) && g_store_n < STORE_MAX) {
        char *eq = strchr(line, '='), *end;
        if (line[0] == '#' || !eq)
            continue;
        *eq = 0;
        for (end = eq + 1 + strlen(eq + 1); end > eq + 1 && (end[-1] == '\n' || end[-1] == '\r' ||
                                                           end[-1] == ' '); end--)
            end[-1] = 0;
        snprintf(g_store[g_store_n].key, sizeof g_store[0].key, "%s", line);
        snprintf(g_store[g_store_n].val, sizeof g_store[0].val, "%s", eq + 1);
        g_store_n++;
    }
    fclose(fp);
    fprintf(stderr, "[VR] the VR menu's choices from %s (%d)\n", path, g_store_n);
    return 1;
}

static const char *menu_store_get(const char *key)
{
    int i;

    menu_store_load();
    for (i = 0; i < g_store_n; i++)
        if (!strcmp(g_store[i].key, key))
            return g_store[i].val;
    return NULL;
}

/* A number kept by the menu, unless the environment sets it. */
static double menu_store_num(const char *env, const char *key, double cur)
{
    const char *e = env ? getenv(env) : NULL;
    const char *v;

    if (e && *e)
        return cur;
    v = menu_store_get(key);
    return v ? atof(v) : cur;
}

static void title_opt_key(const char *label, char *out, size_t n)
{
    size_t i, k = 0;
    const char *pre = "title_";

    for (i = 0; pre[i] && k + 1 < n; i++)
        out[k++] = pre[i];
    for (i = 0; label[i] && k + 1 < n; i++) {
        char c = label[i];
        out[k++] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : (c == ' ' ? '_' : c);
    }
    out[k] = 0;
}

/* The title's frame rate row, where it has one (xbox_vr_menu_rate_choice):
 * its value, and the values that mean steady, full and automatic. */
static struct { float *value; float v[3]; } g_rate;

static int rate_choice_get(void)
{
    int k;

    if (!g_rate.value)
        return -1;
    for (k = 0; k < 3; k++)
        if (fabs((double)*g_rate.value - (double)g_rate.v[k]) < 0.01)
            return k;
    return -1;
}

static void rate_choice_put(int rate)
{
    if (g_rate.value && rate >= 0 && rate < 3)
        *g_rate.value = g_rate.v[rate];
}

void xbox_vr_menu_rate_choice(float *value, float steady, float full, float automatic)
{
    g_rate.value = value;
    g_rate.v[VR_RATE_STEADY] = steady;
    g_rate.v[VR_RATE_FULL] = full;
    g_rate.v[VR_RATE_AUTO] = automatic;
}

static void perf_get(PerfSet *o)
{
    o->eye = S.eye_scale;
    o->msaa = S.msaa >= 3 ? 4 : S.msaa >= 2 ? 2 : 1;
    o->refresh = S.want_refresh;
    o->cpu = S.cpu_level;
    o->gpu = S.gpu_level;
    o->ss = S.supersample;
    o->sharpen = S.sharpen;
    o->aniso = S.aniso;
    o->fov = S.foveation;
    o->glows = S.glows_on;
    o->own = S.own_lights;
    o->pools = S.light_pools;
    o->shadows = S.light_shadows;
    o->ao = S.ao;
    o->sw = S.spacewarp;
    o->dynres = S.dynres;
    o->rate = rate_choice_get();
}

static void perf_put(const PerfSet *v)
{
    VrPerf p;
    int i, best = -1;

    S.eye_scale = clampd(v->eye, 0.6, 1.5);
    S.msaa = v->msaa >= 4 ? 4 : v->msaa >= 2 ? 2 : 1;
    /* The display's own rate nearest the one asked (120 where it has it). */
    S.want_refresh = v->refresh;
    vr_rt_perf(&p);
    for (i = 0; i < p.nrates; i++)
        if (best < 0 || fabs(p.rates[i] - v->refresh) < fabs(p.rates[best] - v->refresh))
            best = i;
    if (best >= 0)
        S.want_refresh = p.rates[best];
    S.cpu_level = (int)clampd(v->cpu, 0, 4);
    S.gpu_level = (int)clampd(v->gpu, 0, 4);
    S.supersample = (int)clampd(v->ss, 0, 2);
    S.sharpen = (int)clampd(v->sharpen, 0, 3);
    S.aniso = (int)clampd(v->aniso, 1, 16);
    S.foveation = v->fov;
    S.glows_on = !!v->glows;
    S.own_lights = !!v->own;
    S.light_pools = !!v->pools;
    S.light_shadows = !!v->shadows;
    S.ao = (int)clampd(v->ao, 0, 2);
    /* How the frames are paced, where the set says (-1: as it is). */
    if (v->sw >= 0)
        S.spacewarp = (int)clampd(v->sw, 0, 3);
    if (v->dynres >= 0)
        S.dynres = !!v->dynres;
    rate_choice_put(v->rate);
}

static void perf_format(const PerfSet *v, char *out, size_t n)
{
    snprintf(out, n, "%.2f %d %.0f %d %d %d %d %d %d %d %d %d %d %d %d %d %d", v->eye, v->msaa,
             (double)v->refresh, v->cpu, v->gpu, v->ss, v->sharpen, v->aniso, v->fov, v->glows,
             v->own, v->pools, v->shadows, v->ao, v->sw, v->dynres, v->rate);
}

static int perf_parse(const char *s, PerfSet *v)
{
    double eye, hz;
    int m, c, g, ss, sh, an, fv, gl, ow, po, sd, ao, sw = -1, dr = -1, rt = -1, got;

    /* 14 values in a slot kept by an older build: SpaceWarp, dynamic
     * resolution and the frame rate are then left as they are. */
    got = sscanf(s, "%lf %d %lf %d %d %d %d %d %d %d %d %d %d %d %d %d %d", &eye, &m, &hz, &c, &g,
                 &ss, &sh, &an, &fv, &gl, &ow, &po, &sd, &ao, &sw, &dr, &rt);
    if ((got != 14 && got != 17) || fv < 0 || fv > 4)
        return 0;
    if (got == 14)
        sw = dr = rt = -1;
    v->eye = eye; v->msaa = m; v->refresh = (float)hz; v->cpu = c; v->gpu = g; v->ss = ss;
    v->sharpen = sh; v->aniso = an; v->fov = fv; v->glows = gl; v->own = ow; v->pools = po;
    v->shadows = sd; v->ao = ao; v->sw = sw; v->dynres = dr; v->rate = rt;
    return 1;
}

/* A slot's values, short, for its LOAD row. */
static void perf_brief(const PerfSet *v, char *out, size_t n)
{
    static const char *const fov[5] = { "fov off", "fov low", "fov med", "fov high", "fov auto" };
    if (v->msaa > 1)
        snprintf(out, n, "%.1fx, %dx AA, %s", v->eye, v->msaa, fov[v->fov]);
    else
        snprintf(out, n, "%.1fx, %s", v->eye, fov[v->fov]);
}

static void menu_store_apply(void)
{
    S.gun_scale = clampd(menu_store_num("RECOMP_VR_GUN_SCALE", "vr_gun_scale", S.gun_scale), 0.5, 2.0);
    S.gun_offset[0] = menu_store_num("RECOMP_VR_GUN_OFFSET", "vr_gun_right", S.gun_offset[0]);
    S.gun_offset[1] = menu_store_num("RECOMP_VR_GUN_OFFSET", "vr_gun_up", S.gun_offset[1]);
    S.gun_offset[2] = menu_store_num("RECOMP_VR_GUN_OFFSET", "vr_gun_back", S.gun_offset[2]);
    S.gun_angle = clampd(menu_store_num("RECOMP_VR_GUN_ANGLE", "vr_gun_angle", S.gun_angle),
                         -GUN_ANGLE_MAX, GUN_ANGLE_MAX);
    S.snap = (int)menu_store_num("RECOMP_VR_SNAP_TURN", "vr_snap_turn", S.snap);
    S.smooth_speed = menu_store_num("RECOMP_VR_TURN_SPEED", "vr_turn_speed", S.smooth_speed);
    S.hud_dist = (float)menu_store_num("RECOMP_VR_HUD_DISTANCE", "vr_hud_distance", S.hud_dist);
    S.loose_2d = (int)menu_store_num("RECOMP_VR_LOOSE_2D", "vr_loose_2d", S.loose_2d);
    S.glow_dist = menu_store_num("RECOMP_VR_GLOW_DISTANCE", "vr_glow_distance", S.glow_dist);
    S.lens_scale = clampd(menu_store_num("RECOMP_VR_LENS_SCALE", "vr_lens_scale", S.lens_scale), 0.3, 4.0);
    S.lens_up = clampd(menu_store_num("RECOMP_VR_LENS_UP", "vr_lens_up", S.lens_up), -0.15, 0.15);
    S.lens_back = clampd(menu_store_num("RECOMP_VR_LENS_BACK", "vr_lens_back", S.lens_back), -0.3, 0.3);
    S.eye_scale = clampd(menu_store_num("RECOMP_VR_EYE_SCALE", "vr_eye_scale", S.eye_scale), 0.5, 1.5);
    S.msaa = (int)menu_store_num("RECOMP_VR_MSAA", "vr_msaa_v2", S.msaa);
    S.want_refresh = (float)menu_store_num("RECOMP_VR_REFRESH", "vr_refresh", S.want_refresh);
    S.cpu_level = (int)clampd(menu_store_num("RECOMP_VR_CPU_LEVEL", "vr_cpu_level", S.cpu_level), 0, 4);
    S.gpu_level = (int)clampd(menu_store_num("RECOMP_VR_GPU_LEVEL", "vr_gpu_level", S.gpu_level), 0, 4);
    S.supersample = (int)clampd(menu_store_num("RECOMP_VR_SUPERSAMPLE", "vr_supersample", S.supersample), 0, 2);
    S.sharpen = (int)clampd(menu_store_num("RECOMP_VR_SHARPEN", "vr_sharpen", S.sharpen), 0, 3);
    S.foveation = (int)clampd(menu_store_num("RECOMP_VR_FOVEATION", "vr_foveation", S.foveation), 0, 4);
    S.aniso = (int)clampd(menu_store_num("RECOMP_ANISO", "vr_anisotropy", S.aniso), 1, 16);
    S.glows_on = (int)menu_store_num("RECOMP_VR_GLOWS", "vr_glows", S.glows_on);
    S.own_lights = (int)menu_store_num("RECOMP_VR_OWN_LIGHTS", "vr_own_lights", S.own_lights);
    S.light_pools = (int)menu_store_num("RECOMP_VR_LIGHT_POOLS", "vr_light_pools", S.light_pools);
    S.light_shadows = (int)menu_store_num("RECOMP_VR_LIGHT_SHADOWS", "vr_light_shadows", S.light_shadows);
    S.ao = (int)menu_store_num("RECOMP_VR_AO", "vr_ao", S.ao);
    S.haze = (int)clampd(menu_store_num("RECOMP_VR_HAZE", "vr_haze", S.haze), 0, 2);
    S.lights_half = (int)menu_store_num("RECOMP_VR_LIGHTS_HALF", "vr_lights_half", S.lights_half) ? 1 : 0;
    S.render_thread = (int)menu_store_num("RECOMP_RHI_THREAD", "render_thread", S.render_thread) ? 1 : 0;
    S.device_thread = (int)menu_store_num("RECOMP_D3D8_DEVICE_THREAD", "device_thread", S.device_thread) ? 1 : 0;
    S.perf_preset = (int)clampd(menu_store_num("RECOMP_VR_PERF_PRESET", "vr_perf_preset", S.perf_preset), 0,
                                PERF_IDS - 1);
    S.perf_slot_at = (int)clampd(menu_store_num(NULL, "vr_perf_slot_at", S.perf_slot_at), 0, PERF_SLOTS - 1);
    {
        int k;
        for (k = 0; k < PERF_SLOTS; k++) {
            char key[24];
            const char *v;
            snprintf(key, sizeof key, "vr_perf_slot%d", k + 1);
            if ((v = menu_store_get(key)) != NULL)
                S.perf_slot_set[k] = perf_parse(v, &S.perf_slot[k]);
        }
    }
    S.spread = (int)clampd(menu_store_num("RECOMP_VR_SPREAD", "vr_spread", S.spread), 0, 3);
    S.two_hand = (int)menu_store_num("RECOMP_VR_TWO_HAND", "vr_two_hand", S.two_hand);
    S.breath_rest = (int)clampd(menu_store_num("RECOMP_VR_HOLD_BREATH", "vr_hold_breath", S.breath_rest), 0, 30);
    S.laser = (int)menu_store_num("RECOMP_VR_LASER", "vr_laser", S.laser);
    S.gun_ammo = (int)clampd(menu_store_num("RECOMP_VR_GUN_AMMO", "vr_gun_ammo", S.gun_ammo), 0, 2) ? 1 : 0;
    S.gun_hud_mm = clampd(menu_store_num("RECOMP_VR_GUN_AMMO_MM", "vr_gun_ammo_mm", S.gun_hud_mm), 0.25, 1.0);
    S.hud_layer = (int)menu_store_num("RECOMP_VR_HUD_LAYER", "vr_hud_layer", S.hud_layer) ? 1 : 0;
    S.wrist_mode = (int)clampd(menu_store_num("RECOMP_VR_WRIST_HUD", "vr_wrist_hud", S.wrist_mode), 0, 2);
    S.wrist_side = (int)menu_store_num("RECOMP_VR_WRIST_SIDE", "vr_wrist_side", S.wrist_side) ? 1 : 0;
    S.wrist_lowered = (int)menu_store_num("RECOMP_VR_WRIST_LOWERED", "vr_wrist_lowered", S.wrist_lowered) ? 1 : 0;
    S.wrist_scale[0] = clampd(menu_store_num("RECOMP_VR_WRIST_SIZE_0", "vr_wrist_size_0", S.wrist_scale[0]), 0.5, 2.0);
    S.wrist_scale[1] = clampd(menu_store_num("RECOMP_VR_WRIST_SIZE_1", "vr_wrist_size_1", S.wrist_scale[1]), 0.5, 2.0);
    S.wrist_hand[0] = (int)clampd(menu_store_num("RECOMP_VR_WRIST_HAND_0", "vr_wrist_hand_0", S.wrist_hand[0]), 0, 2);
    S.wrist_hand[1] = (int)clampd(menu_store_num("RECOMP_VR_WRIST_HAND_1", "vr_wrist_hand_1", S.wrist_hand[1]), 0, 2);
    S.wrist_along = clampd(menu_store_num("RECOMP_VR_WRIST_ALONG", "vr_wrist_along", S.wrist_along), 0.0, 0.20);
    S.wrist_out = clampd(menu_store_num("RECOMP_VR_WRIST_OUT", "vr_wrist_out", S.wrist_out), 0.0, 0.08);
    S.menu_curved = (int)menu_store_num("RECOMP_VR_MENU_CURVED", "vr_menu_curved", S.menu_curved) ? 1 : 0;
    S.menu_dist = clampd(menu_store_num("RECOMP_VR_MENU_DISTANCE", "vr_menu_distance", S.menu_dist), 0.6, 1.6);
    S.menu_scale = clampd(menu_store_num("RECOMP_VR_MENU_SIZE", "vr_menu_size", S.menu_scale), 0.7, 1.3);
    S.vignette = (int)menu_store_num("RECOMP_VR_VIGNETTE", "vr_vignette", S.vignette);
    S.crouch_head = (int)menu_store_num("RECOMP_VR_CROUCH_HEAD", "vr_crouch_head", S.crouch_head) ? 1 : 0;
    S.steps = (int)menu_store_num("RECOMP_VR_STEPS", "vr_steps", S.steps) ? 1 : 0;
    S.room = (int)menu_store_num("RECOMP_VR_ROOM_ECHO", "vr_room_echo", S.room) ? 1 : 0;
    S.left_handed = (int)menu_store_num("RECOMP_VR_LEFT_HANDED", "vr_left_handed", S.left_handed) ? 1 : 0;
    S.screen_dist = (float)clampd(menu_store_num("RECOMP_VR_SCREEN_DISTANCE", "vr_screen_distance",
                                                 S.screen_dist), 1.0, 6.0);
    S.screen_deg = (float)clampd(menu_store_num("RECOMP_VR_SCREEN_WIDTH", "vr_screen_width", S.screen_deg),
                                 30.0, 110.0);
    S.menu_adv = (int)menu_store_num("RECOMP_VR_MENU_ADVANCED", "vr_menu_advanced", S.menu_adv) ? 1 : 0;
    S.dev_menu = (int)menu_store_num("RECOMP_VR_DEV_MENU", "vr_dev_menu", S.dev_menu) ? 1 : 0;
    /* By the pages' order now (vr_page_locks2), else as kept by the old
     * order and moved over (page_locks_from_old). */
    if (menu_store_get("vr_page_locks2"))
        S.page_locks = (unsigned)menu_store_num(NULL, "vr_page_locks2", (double)S.page_locks);
    else if (menu_store_get("vr_page_locks"))
        S.page_locks = page_locks_from_old((unsigned)menu_store_num(NULL, "vr_page_locks", 0.0));
    /* The research switch (recomp_env.txt) wins over a stored choice, as
     * RECOMP_VR_SPACEWARP does; the menu still turns it off and on during
     * the session. */
    if (recomp_config_int("RECOMP_VR_SPACEWARP_PROBE", NULL, 0) <= 0)
        S.spacewarp = (int)clampd(menu_store_num("RECOMP_VR_SPACEWARP", "vr_spacewarp", S.spacewarp), 0, 3);
    S.dynres = (int)menu_store_num("RECOMP_VR_DYNRES", "vr_dynres", S.dynres) ? 1 : 0;
    S.haptics = (int)clampd(menu_store_num("RECOMP_VR_HAPTICS", "vr_haptics", S.haptics), 0, 3);
    S.crouch_depth = clampd(menu_store_num("RECOMP_VR_CROUCH_DEPTH", "vr_crouch_depth", S.crouch_depth), 0.15, 0.60);
    S.vis_preset = (int)menu_store_num("RECOMP_VR_PRESET", "vr_preset", S.vis_preset);
    S.vis_bright = menu_store_num("RECOMP_VR_BRIGHTNESS", "vr_brightness", S.vis_bright);
    S.vis_contrast = menu_store_num("RECOMP_VR_CONTRAST", "vr_contrast", S.vis_contrast);
    S.vis_colour = menu_store_num("RECOMP_VR_COLOUR", "vr_colour", S.vis_colour);
    S.vis_gamma = menu_store_num("RECOMP_VR_GAMMA", "vr_gamma", S.vis_gamma);
    S.vis_warmth = menu_store_num("RECOMP_VR_WARMTH", "vr_warmth", S.vis_warmth);
    S.flick = (int)menu_store_num("RECOMP_VR_FLICK_RELOAD", "vr_flick_reload", S.flick);
    S.punch = (int)menu_store_num("RECOMP_VR_PUNCH", "vr_punch", S.punch);
    S.gun_melee = (int)menu_store_num("RECOMP_VR_GUN_MELEE", "vr_gun_melee", S.gun_melee) ? 1 : 0;
    S.gun_sway = (int)menu_store_num("RECOMP_VR_GUN_SWAY", "vr_gun_sway", S.gun_sway);
    S.arm_sway = (int)menu_store_num("RECOMP_VR_ARM_SWAY", "vr_arm_sway", S.arm_sway);
    {
        /* Controls remapped on the CONTROLS page, which earlier builds had:
         * still kept, until DEVELOPER's RESET CONTROLS. */
        int i, k;
        for (i = 0; i < C_COUNT; i++) {
            const char *v = menu_store_get(k_controls[i].key);
            if (!v || getenv("RECOMP_VR_NO_MENU_BINDS"))
                continue;
            for (k = 0; k < B_COUNT; k++)
                if (!strcmp(v, k_bind_names[k])) {
                    S.bind[i] = k;
                    S.bind_set[i] = 1;
                    S.bind_menu[i] = 1;
                }
        }
    }
    {
        /* The title's rows registered before the file could be read. */
        int t;
        char key[40];
        const char *v;
        for (t = 0; t < g_title_opts; t++) {
            if (g_title_opt[t].kind || g_title_opt[t].nokeep)
                continue;               /* a button or a line, or the title's: nothing kept */
            snprintf(key, sizeof key, "%s", g_title_opt[t].key);
            if ((v = menu_store_get(key)) != NULL) {
                float x = (float)atof(v);
                *g_title_opt[t].value = x < g_title_opt[t].lo ? g_title_opt[t].lo :
                                        x > g_title_opt[t].hi ? g_title_opt[t].hi : x;
            }
        }
    }
}

/* Apply the kept choices once the file is read; until then, try again
 * now and then (vr_core_set_controls). */
static void menu_store_try_apply(void)
{
    if (S.store_applied || !menu_store_load())
        return;
    S.store_applied = 1;
    menu_store_apply();
    if (g_net_kept)
        g_net_kept();                   /* the NETWORK page's session, as it was left */
    S.gen++;
    fprintf(stderr, "[VR] the VR menu's choices applied: %s, eyes %.2fx, MSAA %dx\n",
            vr_core_preset_name(), S.eye_scale, S.msaa >= 3 ? 4 : S.msaa >= 2 ? 2 : 1);
}

double vr_core_kept(const char *env, const char *key, double fallback)
{
    const char *e = env ? getenv(env) : NULL;
    const char *v;

    if (e && *e)
        return atof(e);
    if ((v = menu_store_get(key)) != NULL)
        return atof(v);
    {
        /* This headset's own preset, for the rows it has: what the runtime
         * reads once as the session is made must be what the GRAPHICS
         * page then shows (read_settings starts from the same). */
        const PerfSet *d = perf_device();
        if (d) {
            if (!strcmp(key, "vr_eye_scale"))      fallback = d->eye;
            else if (!strcmp(key, "vr_refresh"))   fallback = d->refresh;
            else if (!strcmp(key, "vr_msaa_v2"))   fallback = d->msaa;
            else if (!strcmp(key, "vr_spacewarp")) fallback = d->sw;
            else if (!strcmp(key, "vr_dynres"))    fallback = d->dynres;
        }
    }
    return recomp_config_float(NULL, key, fallback);
}

/* What a log was measured under (else an assessment has to work the
 * settings out from the menu's changes): every row that decides a frame's
 * work, on one line -- once a few seconds into a run, and each time the VR
 * menu closes with a change. */
void vr_core_log_settings(const char *when)
{
    static const char *const dev[3] = { "none", "Quest 2", "Quest 3" };
    static const char *const lvl[5] = { "power saving", "low", "high", "boost", "Auto" };
    static const char *const filters[4] = { "off", "normal", "quality", "auto" };
    static const char *const fov[5] = { "off", "low", "medium", "high", "auto" };
    static const char *const ao[3] = { "off", "low", "high" };
    static const char *const haze[3] = { "off", "VR", "the game's" };
    static const char *const sw[4] = { "off", "on", "motion", "motion B" };
    static const char *const rate[3] = { "steady", "full", "auto" };
    int d, at, r;

    read_settings();
    d = vr_rt_device();
    at = perf_at(S.perf_preset);
    r = rate_choice_get();
    fprintf(stderr, "[VR] settings (%s): headset %s, preset %s; display %.0f Hz, eyes %.2fx, "
            "anti-aliasing %dx, frame rate %s, SpaceWarp %s, dynamic resolution %s; CPU %s, GPU %s; "
            "texture filter %dx, foveation %s, supersampling %s, sharpening %s; glows %d, VR lights %d, "
            "pools %d, shadows %d, ambient occlusion %s, heat haze %s, lights at half resolution %d\n",
            when ? when : "now", dev[d >= 0 && d < 3 ? d : 0],
            at >= 0 ? k_perf[at].name :
            S.perf_preset >= PERF_SLOT0 && S.perf_preset < PERF_CUSTOM ? "the player's own (a slot)" : "custom",
            (double)S.want_refresh, S.eye_scale, S.msaa >= 3 ? 4 : S.msaa >= 2 ? 2 : 1,
            r >= 0 ? rate[r] : g_rate.value ? "the title's own" : "not the title's to choose",
            sw[S.spacewarp >= 0 && S.spacewarp <= 3 ? S.spacewarp : 0], S.dynres ? "on" : "off",
            lvl[S.cpu_level >= 0 && S.cpu_level <= 4 ? S.cpu_level : 4],
            lvl[S.gpu_level >= 0 && S.gpu_level <= 4 ? S.gpu_level : 4], S.aniso, fov[S.foveation],
            filters[S.supersample >= 0 && S.supersample <= 2 ? S.supersample : 0],
            filters[S.sharpen >= 0 && S.sharpen <= 3 ? S.sharpen : 0], S.glows_on, S.own_lights,
            S.light_pools, S.light_shadows, VR_AO_REMOVED ? "removed" : ao[S.ao >= 0 && S.ao <= 2 ? S.ao : 0],
            haze[S.haze >= 0 && S.haze <= 2 ? S.haze : 1], S.lights_half);
}

void vr_core_perf_wants(VrPerfWants *out)
{
    read_settings();
    out->refresh = S.want_refresh;
    out->cpu = S.cpu_level;
    out->gpu = S.gpu_level;
    out->supersample = S.supersample;
    out->sharpen = S.sharpen;
    out->foveation = S.foveation;
    out->msaa_now = S.msaa_now;
    out->aniso = S.aniso;
}

int vr_core_glows_on(void) { return S.glows_on; }

/* The comfort vignette's strength now (0 none .. 1 all), with the menu's
 * setting folded in: LOW darkens less and from further out. */
double vr_core_vignette(double *inner, double *outer)
{
    if (S.vignette <= 0 || S.vig <= 0.001) {
        *inner = *outer = 1.0;
        return 0.0;
    }
    if (S.vignette >= 2) {
        *inner = 0.22;
        *outer = 0.48;
        return S.vig;
    }
    *inner = 0.32;
    *outer = 0.58;
    return 0.8 * S.vig;
}

int xbox_vr_own_lights(void)
{
    return S.own_lights && S.glows_on && S.mode == XBOX_VR_MODE_STEREO;
}

/* The lights left out for now to hold the frame rate (vr_openxr.c
 * governor_frame): the rows stay as the player set them, and each comes
 * back when the GPU has room. */
static int g_shed;

void vr_core_set_shed(int bits)
{
    if (bits != g_shed) {
        g_shed = bits;
        S.gen++;
    }
}

/* The next light worth leaving out, given what is on and what is out
 * already -- the dearest first: the screen-space shadows (up to eight depth
 * reads a lit pixel), ambient occlusion (every pixel), then the pools
 * themselves. Last, the glows are not left out but drawn at half the size
 * (a quarter of the pixels): Siberia's floodlights cost up to 7.7 ms of the
 * GPU a title frame in their glows alone, with the rest already out. 0:
 * nothing left that would change the frame.
 *
 * The glows only where they cover enough of the view to be worth it
 * (xbox_vr_set_glow_cover), or in a level the title says is heavy. At half
 * the size they take two passes of their own and a read of the whole
 * picture to put back, whatever they cover: in the ice arena and the
 * MapMaker's maps, whose glows covered from nothing to a fifth of an eye's
 * picture, the lights went from 0.2-0.5 ms of the GPU a title frame to
 * 1.9-3.0, and with the GPU never having room after that they stayed so for
 * the rest of the level. Siberia's floodlights cover one to two and a half
 * eyes' pictures. */
#define VR_GLOWS_HALF_COVER 1.0f        /* eyes' pictures covered, on average */
static volatile float g_glow_cover;

void xbox_vr_set_glow_cover(float eyes)
{
    g_glow_cover = eyes;
}

int vr_core_shed_next(int shed)
{
    int own = S.own_lights && S.glows_on, pools = own && S.light_pools && !(shed & VR_SHED_POOLS);

    if (!(shed & VR_SHED_SHADOWS) && S.light_shadows && pools)
        return VR_SHED_SHADOWS;
    if (!VR_AO_REMOVED && !(shed & VR_SHED_AO) && S.ao > 0)
        return VR_SHED_AO;
    if (pools)
        return VR_SHED_POOLS;
    if (own && !(shed & VR_SHED_GLOWS) && (g_glow_cover >= VR_GLOWS_HALF_COVER || vr_core_level_heavy()))
        return VR_SHED_GLOWS;
    return 0;
}

/* xbox_vr_new_level: how many levels a title has said were loaded, and the
 * last one's number, for the governor to see at its next frame. One writer
 * (the title's thread), read once a frame. */
static volatile unsigned g_levels, g_level_last;
static volatile int g_level_heavy;

void xbox_vr_new_level(unsigned level)
{
    g_level_last = level;
    g_level_heavy = 0;
    g_levels++;
}

/* xbox_vr_heavy_level: the same, with the level marked heavy (written
 * before the count, so the governor never sees the new count without it). */
void xbox_vr_heavy_level(unsigned level)
{
    g_level_last = level;
    g_level_heavy = 1;
    g_levels++;
}

static char g_level_name[32];
static float g_pos[3];
static int g_pos_set;

void xbox_vr_level_name(const char *name)
{
    snprintf(g_level_name, sizeof g_level_name, "%s", name ? name : "");
}

void xbox_vr_note_pos(float x, float y, float z)
{
    g_pos[0] = x;
    g_pos[1] = y;
    g_pos[2] = z;
    g_pos_set = 1;
}

const char *vr_core_level_name(void)
{
    return g_level_name;
}

int vr_core_pos(float out[3])
{
    out[0] = g_pos[0];
    out[1] = g_pos[1];
    out[2] = g_pos[2];
    return g_pos_set;
}

void xbox_vr_crash_where(char *out, size_t n)
{
    if (!g_levels)
        snprintf(out, n, "no level yet");
    else if (g_level_name[0])
        snprintf(out, n, "level %u (%s)", g_level_last, g_level_name);
    else
        snprintf(out, n, "level %u", g_level_last);
}

/* The graphics preset in use, by name: a headset's or the player's own
 * (a slot), else "custom". */
const char *vr_core_preset_name(void)
{
    int at = perf_at(S.perf_preset);

    if (at >= 0)
        return k_perf[at].name;
    if (S.perf_preset >= PERF_SLOT0 && S.perf_preset < PERF_CUSTOM) {
        static char mine[24];
        snprintf(mine, sizeof mine, "My preset %d", S.perf_preset - PERF_SLOT0 + 1);
        return mine;
    }
    return "Custom";
}

unsigned vr_core_levels(unsigned *last)
{
    if (last)
        *last = g_level_last;
    return g_levels;
}

int vr_core_level_heavy(void)
{
    return g_level_heavy;
}

int xbox_vr_glows_half(void)
{
    return (g_shed & VR_SHED_GLOWS) && xbox_vr_own_lights();
}

int xbox_vr_light_pools(void)
{
    return S.light_pools && !(g_shed & VR_SHED_POOLS) && xbox_vr_own_lights();
}

/* ANTI-ALIASING: the samples the eyes' scene is drawn with (1, 2 or 4), read
 * when the device makes it (d3d8_device.c), so a change takes effect at the
 * next start; and what the renderer could give, for the menu. */
static int msaa_samples(double v)
{
    return v >= 3.0 ? 4 : v >= 1.5 ? 2 : 1;
}

int xbox_vr_msaa(void)
{
    read_settings();
    return msaa_samples(vr_core_kept("RECOMP_VR_MSAA", "vr_msaa_v2", S.msaa));
}

void xbox_vr_msaa_now(int samples)
{
    S.msaa_now = samples;
}

int xbox_vr_haze(void)
{
    static int test = -1;

    if (test < 0) {
        const char *v = getenv("RECOMP_VR_HAZE_TEST");
        test = v && *v ? atoi(v) : -1;
        if (test > 2)
            test = 1;
    }
    if (test >= 0)
        return test;
    return S.mode == XBOX_VR_MODE_STEREO ? (S.haze >= 0 && S.haze <= 2 ? S.haze : 1) : 2;
}

int xbox_vr_ao(void)
{
    static int test = -1;

    if (test < 0) {
        const char *v = getenv("RECOMP_VR_AO_TEST");
        test = v && *v ? atoi(v) : 0;
    }
    if (test > 0)
        return test > 2 ? 2 : test;
    if (VR_AO_REMOVED || (g_shed & VR_SHED_AO))
        return 0;
    return S.mode == XBOX_VR_MODE_STEREO && S.ao > 0 ? (S.ao > 2 ? 2 : S.ao) : 0;
}

int xbox_vr_light_shadows(void)
{
    return S.light_shadows && !(g_shed & VR_SHED_SHADOWS) && xbox_vr_light_pools();
}

int xbox_vr_lights_half(void)
{
    read_settings();
    return S.lights_half;
}

int xbox_vr_foveated(void)
{
    read_settings();
    return S.enabled && S.foveation && vr_rt_foveation_ok();
}

/* Asked once, as the renderer's device is made (vr_rt_prepare_device). The
 * kept rows are applied seconds later (menu_store_try_apply, from
 * vr_core_set_controls), so S.render_thread would still be the default
 * here and the row never took effect: it is read from vr_menu.conf
 * directly, as menu_store_apply reads it (the environment still wins). */
int xbox_vr_render_thread(void)
{
    read_settings();
    return menu_store_num("RECOMP_RHI_THREAD", "render_thread", S.render_thread) != 0.0;
}

/* DEVICE THREAD, read as RENDER THREAD is, for the same reason: asked once,
 * at the title's first draw (hle_d3d8_defer_on). */
int xbox_vr_device_thread(void)
{
    read_settings();
    return menu_store_num("RECOMP_D3D8_DEVICE_THREAD", "device_thread", S.device_thread) != 0.0;
}

int vr_core_gun_piece_hidden(int hand, unsigned prog, unsigned count)
{
    int i, want_hand, want_i;

    if (hand < 0 || hand > 1)
        return 0;
    i = ++S.piece_i[hand];
    if (!S.hide_piece)
        return 0;
    want_hand = S.hide_piece > 32 ? 1 : 0;
    want_i = (S.hide_piece - 1) % 32 + 1;
    if (hand != want_hand || i != want_i)
        return 0;
    if (!S.piece_said) {
        S.piece_said = 1;
        fprintf(stderr, "[VR] hide gun piece: the %s gun's draw %d this frame, program %08X, "
                "(the diagnostics' gun draws in this order give its size)\n",
                hand ? "right" : "left", i, prog);
        (void)count;
    }
    return 1;
}

static void menu_changed(void)
{
    S.menu_dirty = 1;
    S.menu_save_due = S.now + 0.75;
}

static int menu_store_save(const char *why)
{
    char path[600], tmp[640];
    FILE *fp;
    int t;

    S.menu_save_due = S.now + 5.0;
    if (!menu_store_path(path, sizeof path)) {
        fprintf(stderr, "[VR] menu: no settings folder yet (%s)\n", why);
        return 0;
    }
    if (!(fp = menu_write_begin(path, tmp))) {
        fprintf(stderr, "[VR] menu: cannot create settings beside %s (%s): %s\n", path, why, strerror(errno));
        return 0;
    }
    fprintf(fp, "# The VR menu's choices (both sticks clicked), written when it closes.\n"
                "# Read at the start over the settings file; delete this file to forget them.\n");
    fprintf(fp, "vr_gun_scale=%.2f\nvr_gun_right=%.2f\nvr_gun_up=%.2f\nvr_gun_back=%.2f\n",
            S.gun_scale, S.gun_offset[0], S.gun_offset[1], S.gun_offset[2]);
    fprintf(fp, "vr_gun_angle=%.0f\n", S.gun_angle);
    fprintf(fp, "vr_snap_turn=%d\nvr_turn_speed=%.0f\nvr_hud_distance=%.1f\n",
            S.snap, S.smooth_speed, (double)S.hud_dist);
    fprintf(fp, "vr_loose_2d=%d\nvr_glow_distance=%.0f\n", S.loose_2d, S.glow_dist);
    fprintf(fp, "vr_lens_scale=%.2f\nvr_lens_up=%.3f\nvr_lens_back=%.3f\n",
            S.lens_scale, S.lens_up, S.lens_back);
    fprintf(fp, "vr_eye_scale=%.1f\nvr_refresh=%.0f\nvr_cpu_level=%d\nvr_gpu_level=%d\n",
            S.eye_scale, (double)S.want_refresh, S.cpu_level, S.gpu_level);
    fprintf(fp, "vr_msaa_v2=%d\n", S.msaa);
    fprintf(fp, "vr_supersample=%d\nvr_sharpen=%d\nvr_anisotropy=%d\nvr_glows=%d\n",
            S.supersample, S.sharpen, S.aniso, S.glows_on);
    fprintf(fp, "vr_foveation=%d\nvr_spread=%d\nvr_own_lights=%d\nvr_light_pools=%d\n", S.foveation,
            S.spread, S.own_lights, S.light_pools);
    fprintf(fp, "vr_gun_ammo=%d\nvr_gun_ammo_mm=%.2f\nvr_hud_layer=%d\n", S.gun_ammo, S.gun_hud_mm,
            S.hud_layer);
    fprintf(fp, "vr_wrist_hud=%d\nvr_wrist_side=%d\nvr_wrist_lowered=%d\nvr_wrist_size_0=%.2f\n"
            "vr_wrist_size_1=%.2f\nvr_wrist_along=%.3f\nvr_wrist_out=%.3f\n", S.wrist_mode, S.wrist_side,
            S.wrist_lowered, S.wrist_scale[0], S.wrist_scale[1], S.wrist_along, S.wrist_out);
    fprintf(fp, "vr_wrist_hand_0=%d\nvr_wrist_hand_1=%d\n", S.wrist_hand[0], S.wrist_hand[1]);
    fprintf(fp, "vr_two_hand=%d\nvr_laser=%d\nvr_flick_reload=%d\nvr_punch=%d\n", S.two_hand,
            S.laser, S.flick, S.punch);
    fprintf(fp, "vr_gun_sway=%d\nvr_arm_sway=%d\nvr_gun_melee=%d\n", S.gun_sway, S.arm_sway, S.gun_melee);
    fprintf(fp, "vr_hold_breath=%d\n", S.breath_rest);
    fprintf(fp, "vr_vignette=%d\nvr_light_shadows=%d\nvr_ao=%d\n",
            S.vignette, S.light_shadows, S.ao);
    fprintf(fp, "vr_perf_preset=%d\nvr_perf_slot_at=%d\n", S.perf_preset, S.perf_slot_at);
    fprintf(fp, "vr_crouch_head=%d\nvr_crouch_depth=%.2f\nvr_haptics=%d\n", S.crouch_head,
            S.crouch_depth, S.haptics);
    /* vr_3d_sound is always 1 (ears_setting): written so that an older
     * build reading this file hears measured ears too. */
    fprintf(fp, "vr_steps=%d\nvr_3d_sound=1\nvr_room_echo=%d\n", S.steps, S.room);
    fprintf(fp, "vr_left_handed=%d\nvr_screen_distance=%.2f\nvr_screen_width=%.0f\nvr_menu_advanced=%d\n",
            S.left_handed, (double)S.screen_dist, (double)S.screen_deg, S.menu_adv);
    if (S.dev_menu)
        fprintf(fp, "vr_dev_menu=1\n");     /* set by hand: kept while it is on */
    fprintf(fp, "vr_page_locks2=%u\n", S.page_locks);
    fprintf(fp, "vr_spacewarp=%d\nvr_dynres=%d\n", S.spacewarp, S.dynres);
    fprintf(fp, "vr_haze=%d\nvr_lights_half=%d\n", S.haze, S.lights_half);
    fprintf(fp, "render_thread=%d\n", S.render_thread);
    fprintf(fp, "device_thread=%d\n", S.device_thread);
    fprintf(fp, "vr_menu_curved=%d\nvr_menu_distance=%.2f\nvr_menu_size=%.2f\n", S.menu_curved,
            S.menu_dist, S.menu_scale);
    {
        int k;
        char v[80];
        for (k = 0; k < PERF_SLOTS; k++)
            if (S.perf_slot_set[k]) {
                perf_format(&S.perf_slot[k], v, sizeof v);
                fprintf(fp, "vr_perf_slot%d=%s\n", k + 1, v);
            }
    }
    fprintf(fp, "vr_preset=%d\nvr_brightness=%.2f\nvr_contrast=%.2f\nvr_colour=%.2f\n"
            "vr_gamma=%.2f\nvr_warmth=%.2f\n", S.vis_preset, S.vis_bright, S.vis_contrast,
            S.vis_colour, S.vis_gamma, S.vis_warmth);
    {
        int i;
        for (i = 0; i < C_COUNT; i++)
            if (S.bind_menu[i])
                fprintf(fp, "%s=%s\n", k_controls[i].key, k_bind_names[S.bind[i]]);
    }
    for (t = 0; t < g_title_opts; t++) {
        if (g_title_opt[t].kind || g_title_opt[t].nokeep)
            continue;
        fprintf(fp, "%s=%g\n", g_title_opt[t].key, (double)*g_title_opt[t].value);
    }
    if (!menu_write_finish(fp, tmp, path, 0)) {
        fprintf(stderr, "[VR] menu: could not save %s (%s): %s\n", path, why, strerror(errno));
        return 0;
    }
    S.menu_dirty = 0;
    /* What was written is what a title option registered later reads. */
    g_store_loaded = 0;
    g_store_n = 0;
    S.store_applied = 1;
    fprintf(stderr, "[VR] menu: its choices kept in %s (%s)\n", path, why);
    vr_core_log_settings(why);
    return 1;
}

static int g_menu_shot;                 /* "save screenshot" asked for (vr_core_menu_take_shot) */
static int g_menu_quit;                 /* QUIT GAME confirmed (vr_core_menu_quit) */
static double g_quit_armed_at;          /* ... its first press, to be pressed again within 4 s */
/* The SAVES page (vr_saves.c): its lists read again when the menu opens
 * and after each change; the save, deleted save and backup shown; a
 * button pressed once that wants a second press (DELETE, RESTORE THIS
 * BACKUP) and when; what the last change came to, on its button, for a
 * few seconds. */
static struct {
    int    fresh, at[3];
    int    armed;
    double armed_at, said_at;
    int    said_item;
    char   said[VR_MENU_VALUE + 1];
} g_sv;
static int g_menu_shots;                /* how many saved this run */

/* A title's row on a toolkit page: play is PLAY_AT + the page. */
#define PLAY_AT 20

/* Where a title's row asked for `page` goes (its play), or -1: the title's
 * own pages 0 to TITLE_PAGES - 1, or one of the toolkit's
 * (XBOX_VR_PAGE_*). */
static int row_where(int page)
{
    if (page >= 0 && page < TITLE_PAGES)
        return 2 + page;
    switch (page) {
    case XBOX_VR_PAGE_GENERAL:  return PLAY_AT + P_GAME;
    case XBOX_VR_PAGE_CONTROLS: return PLAY_AT + P_CONTROLS;
    case XBOX_VR_PAGE_WEAPONS:  return PLAY_AT + P_GUN;
    case XBOX_VR_PAGE_AUDIO:    return PLAY_AT + P_AUDIO;
    case XBOX_VR_PAGE_SCREEN:   return PLAY_AT + P_SCREEN;
    case XBOX_VR_PAGE_HUD:      return PLAY_AT + P_HUD;
    case XBOX_VR_PAGE_GAMEPLAY: return 1;
    case XBOX_VR_PAGE_SAVES:    return PLAY_AT + P_SAVES;
    default:                    return -1;
    }
}

static void title_opt_add_kept(const char *label, float *value, float lo, float hi, float step,
                               const char *const *names, int nnames, int play, const char *heading,
                               int keep)
{
    int i;

    if (!label || !value)
        return;
    for (i = 0; i < g_title_opts; i++)
        if (g_title_opt[i].value == value)
            return;
    if (g_title_opts == TITLE_OPTS) {
        fprintf(stderr, "[VR] menu: no room for the row %s (TITLE_OPTS)\n", label);
        return;
    }
    snprintf(g_title_opt[g_title_opts].label, sizeof g_title_opt[0].label, "%s", label);
    g_title_opt[g_title_opts].value = value;
    g_title_opt[g_title_opts].lo = lo;
    g_title_opt[g_title_opts].hi = hi;
    g_title_opt[g_title_opts].step = step;
    g_title_opt[g_title_opts].names = names;
    g_title_opt[g_title_opts].nnames = nnames;
    g_title_opt[g_title_opts].play = play;
    g_title_opt[g_title_opts].heading = heading;
    g_title_opt[g_title_opts].nokeep = !keep;
    g_title_opt[g_title_opts].def = *value;     /* before the kept choice, below */
    {
        /* Its name in vr_menu.conf: the title's for it, else title_<label>;
         * and one another row is kept under already said (the GAMEPLAY
         * page's AMMO and MapMaker's were both title_ammo: MapMaker's
         * Normal, 2, came back as Endless). */
        int k;
        char *key = g_title_opt[g_title_opts].key;
        title_opt_key(label, key, sizeof g_title_opt[0].key);
        for (k = 0; k < g_row_keys; k++)
            if (heading && strcmp(g_row_key[k].heading, heading) == 0 && strcmp(g_row_key[k].label, label) == 0) {
                snprintf(key, sizeof g_title_opt[0].key, "%s", g_row_key[k].key);
                break;
            }
        for (k = 0; k < g_title_opts && keep; k++)
            if (!g_title_opt[k].kind && !g_title_opt[k].nokeep && strcmp(g_title_opt[k].key, key) == 0)
                fprintf(stderr, "[VR] menu: the rows %s (%s) and %s (%s) are both kept as %s; "
                        "they read each other's value (xbox_vr_row_saved_as)\n", g_title_opt[k].label,
                        g_title_opt[k].heading ? g_title_opt[k].heading : "-", label, heading ? heading : "-", key);
    }
    if (keep) {
        const char *key = g_title_opt[g_title_opts].key;
        const char *v;
        if ((v = menu_store_get(key)) != NULL) {
            char *end;
            double f = strtod(v, &end);
            /* Choices are saved as indices. A damaged entry must not turn
             * a neutral rule into the first or last multiplier. */
            if (names && (end == v || *end || !(f >= lo && f <= hi) || f != (int)f))
                f = *value;
            *value = f < lo ? lo : f > hi ? hi : (float)f;
            fprintf(stderr, "[VR] %s %g, as the VR menu left it\n", label, (double)*value);
        }
    }
    g_title_opts++;
}

void xbox_vr_row_saved_as(const char *heading, const char *label, const char *key)
{
    if (!heading || !label || !key || !*key || g_row_keys >= (int)(sizeof g_row_key / sizeof g_row_key[0]))
        return;
    g_row_key[g_row_keys].heading = heading;
    g_row_key[g_row_keys].label = label;
    g_row_key[g_row_keys].key = key;
    g_row_keys++;
}

static void title_opt_add(const char *label, float *value, float lo, float hi, float step,
                          const char *const *names, int nnames, int play, const char *heading)
{
    title_opt_add_kept(label, value, lo, hi, step, names, nnames, play, heading, 1);
}

void xbox_vr_menu_option(const char *label, float *value, float lo, float hi, float step)
{
    title_opt_add(label, value, lo, hi, step, NULL, 0, 0, NULL);
}

void xbox_vr_menu_choice(const char *label, float *value, const char *const *names, int count)
{
    if (!names || count < 2)
        return;
    if (count > VR_MENU_OPTS)
        count = VR_MENU_OPTS;
    title_opt_add(label, value, 0.0f, (float)(count - 1), 1.0f, names, count, 0, NULL);
}

void xbox_vr_play_choice(const char *heading, const char *label, float *value,
                         const char *const *names, int count)
{
    if (!names || count < 2)
        return;
    if (count > VR_MENU_OPTS)
        count = VR_MENU_OPTS;
    title_opt_add(label, value, 0.0f, (float)(count - 1), 1.0f, names, count, 1, heading);
}

void xbox_vr_title_page_at(int page, const char *name, const char *about)
{
    if (page < 0 || page >= TITLE_PAGES)
        return;
    snprintf(g_title_page[page], sizeof g_title_page[0], "%s", name ? name : "");
    snprintf(g_title_page_about[page], sizeof g_title_page_about[0], "%s", about ? about : "");
}

void xbox_vr_title_page(const char *name, const char *about)
{
    xbox_vr_title_page_at(0, name, about);
}

void xbox_vr_page_choice_at(int page, const char *heading, const char *label, float *value,
                            const char *const *names, int count)
{
    if (!names || count < 2 || row_where(page) < 0)
        return;
    if (count > 20)
        count = 20;                     /* more than VR_MENU_OPTS: the name between arrows */
    title_opt_add(label, value, 0.0f, (float)(count - 1), 1.0f, names, count, row_where(page), heading);
}

void xbox_vr_page_option_at(int page, const char *heading, const char *label, float *value,
                            float lo, float hi, float step)
{
    if (row_where(page) < 0)
        return;
    title_opt_add(label, value, lo, hi, step, NULL, 0, row_where(page), heading);
}

void xbox_vr_page_choice(const char *heading, const char *label, float *value,
                         const char *const *names, int count)
{
    xbox_vr_page_choice_at(0, heading, label, value, names, count);
}

void xbox_vr_page_choice_live(int page, const char *heading, const char *label, float *value,
                              const char *const *names, int count)
{
    if (!names || count < 2 || row_where(page) < 0)
        return;
    if (count > 20)
        count = 20;
    title_opt_add_kept(label, value, 0.0f, (float)(count - 1), 1.0f, names, count, row_where(page),
                       heading, 0);
}

void xbox_vr_page_option_live(int page, const char *heading, const char *label, float *value,
                              float lo, float hi, float step)
{
    if (row_where(page) < 0)
        return;
    title_opt_add_kept(label, value, lo, hi, step, NULL, 0, row_where(page), heading, 0);
}

void xbox_vr_page_option(const char *heading, const char *label, float *value,
                         float lo, float hi, float step)
{
    xbox_vr_page_option_at(0, heading, label, value, lo, hi, step);
}

/* A slider with an arrow button at each end of its bar (the NETWORK page's
 * address, which the slider alone made hard to set; buttons in place of
 * the bar were tried first, and the slider stays). The bar is some 12 cm
 * long a metre away: for 0 to 255 that is half a millimetre of the hand's
 * aim a value, and the value moves again as the trigger is let go. So the
 * bar is for the rough number and the arrows for the exact one. */
void xbox_vr_page_number_at(int page, const char *heading, const char *label, float *value,
                            float lo, float hi, float step)
{
    int i = g_title_opts;

    if (row_where(page) < 0 || !(step > 0.0f))
        return;
    title_opt_add(label, value, lo, hi, step, NULL, 0, row_where(page), heading);
    if (g_title_opts > i)
        g_title_opt[i].stepper = 1;
}

/* A button or a line of the title's on its page: not a value, nothing kept. */
static void title_row_add(int page, const char *heading, const char *label, int kind,
                          int *presses, const char *text)
{
    int i, where = row_where(page);

    if (!label || where < 0)
        return;
    if (g_title_opts == TITLE_OPTS) {
        fprintf(stderr, "[VR] menu: no room for the row %s (TITLE_OPTS)\n", label);
        return;
    }
    for (i = 0; i < g_title_opts; i++)
        if (g_title_opt[i].kind == kind && g_title_opt[i].play == where &&
            !strcmp(g_title_opt[i].label, label))
            return;
    i = g_title_opts++;
    memset(&g_title_opt[i], 0, sizeof g_title_opt[i]);
    snprintf(g_title_opt[i].label, sizeof g_title_opt[i].label, "%s", label);
    g_title_opt[i].value = &g_title_opt[i].own;
    g_title_opt[i].hi = 1.0f;
    g_title_opt[i].step = 1.0f;
    g_title_opt[i].play = where;
    g_title_opt[i].heading = heading;
    g_title_opt[i].kind = kind;
    g_title_opt[i].presses = presses;
    g_title_opt[i].text = text;
}

void xbox_vr_page_button(int page, const char *heading, const char *label, int *presses,
                         const char *text)
{
    if (presses)
        title_row_add(page, heading, label, 1, presses, text);
}

void xbox_vr_page_text(int page, const char *heading, const char *label, const char *text)
{
    title_row_add(page, heading, label, 2, NULL, text);
}

void xbox_vr_page_picker(int page, const char *heading, const char *label, int *moves,
                         const char *text)
{
    if (moves)
        title_row_add(page, heading, label, 3, moves, text);
}

void xbox_vr_page_progress(int page, const char *heading, const char *label, const float *frac,
                           const char *text)
{
    int i = g_title_opts;
    if (!frac)
        return;
    title_row_add(page, heading, label, 4, NULL, text);
    if (g_title_opts > i)
        g_title_opt[i].frac = frac;
}

/* What a title's row does (xbox_vr_row_help), by its label; and each of
 * its pages' picture (xbox_vr_page_canvas). */
static struct { char label[16]; const char *text; } g_row_help[TITLE_OPTS];
static int g_row_helps;
static struct {
    int set;
    const char *head, *caption;
    const XboxVrShape *shapes;
    const int *count;
} g_canvas[TITLE_PAGES];

void xbox_vr_row_help(const char *label, const char *text)
{
    int i;

    if (!label)
        return;
    for (i = 0; i < g_row_helps; i++)
        if (!strcmp(g_row_help[i].label, label))
            break;
    if (i == g_row_helps) {
        if (g_row_helps == TITLE_OPTS)
            return;
        g_row_helps++;
        snprintf(g_row_help[i].label, sizeof g_row_help[i].label, "%s", label);
    }
    g_row_help[i].text = text;
}

/* What a row of the title's is called in the menu (xbox_vr_row_name): by
 * label, asked for before or after the row is added; the label stays its
 * key in vr_menu.conf. */
static struct { char label[16]; const char *name; } g_row_name[TITLE_OPTS];
static int g_row_names;

void xbox_vr_row_name(const char *label, const char *name)
{
    int i;

    if (!label)
        return;
    for (i = 0; i < g_row_names; i++)
        if (!strcmp(g_row_name[i].label, label))
            break;
    if (i == g_row_names) {
        if (g_row_names == TITLE_OPTS)
            return;
        g_row_names++;
        snprintf(g_row_name[i].label, sizeof g_row_name[i].label, "%s", label);
    }
    g_row_name[i].name = name;
}

static const char *title_row_name(const char *label)
{
    int i;

    for (i = 0; i < g_row_names; i++)
        if (!strcmp(g_row_name[i].label, label) && g_row_name[i].name)
            return g_row_name[i].name;
    return label;
}

/* Rows out of use for now (xbox_vr_row_lock): by label, asked for before
 * or after the row is added. */
static struct { char label[16]; const int *lock; const char *text; } g_row_lock[TITLE_OPTS];
static int g_row_locks;

void xbox_vr_row_lock(const char *label, const int *locked, const char *text)
{
    int i;

    if (!label || !locked)
        return;
    for (i = 0; i < g_row_locks; i++)
        if (!strcmp(g_row_lock[i].label, label))
            break;
    if (i == g_row_locks) {
        if (g_row_locks == TITLE_OPTS)
            return;
        g_row_locks++;
        snprintf(g_row_lock[i].label, sizeof g_row_lock[i].label, "%s", label);
    }
    g_row_lock[i].lock = locked;
    g_row_lock[i].text = text;
    for (i = 0; i < g_title_opts; i++)
        if (!g_title_opt[i].kind && !strcmp(g_title_opt[i].label, label)) {
            g_title_opt[i].lock = locked;
            g_title_opt[i].lock_text = text;
        }
}

/* What a locked row shows, or NULL when the row is in use. */
static const char *title_opt_locked(int t)
{
    if (!g_title_opt[t].lock) {
        /* Locked by label before the row was added. */
        int i;
        for (i = 0; i < g_row_locks; i++)
            if (!g_title_opt[t].kind && !strcmp(g_row_lock[i].label, g_title_opt[t].label)) {
                g_title_opt[t].lock = g_row_lock[i].lock;
                g_title_opt[t].lock_text = g_row_lock[i].text;
                break;
            }
    }
    if (!g_title_opt[t].lock || !*g_title_opt[t].lock)
        return NULL;
    return g_title_opt[t].lock_text ? g_title_opt[t].lock_text : "Not now";
}

/* Rows of the title's on `page`, under `heading` (NULL any), called `label`
 * (NULL all): t for each, in turn, from *at. */
static int title_rows_next(int page, const char *heading, const char *label, int *at)
{
    int where = row_where(page);

    for (; *at < g_title_opts; (*at)++) {
        int t = *at;
        if (where < 0 || g_title_opt[t].play != where)
            continue;
        if (heading && strcmp(g_title_opt[t].heading ? g_title_opt[t].heading : "", heading))
            continue;
        if (label && strcmp(g_title_opt[t].label, label))
            continue;
        (*at)++;
        return t;
    }
    return -1;
}

void xbox_vr_page_advanced(int page, const char *heading, const char *label)
{
    int at = 0, t;
    while ((t = title_rows_next(page, heading, label, &at)) >= 0)
        g_title_opt[t].adv = 1;
}

/* Help and a lock for one page's rows of a label, not every page's: two
 * pages may each have a row of one label, and the by-label forms gave both
 * rows whichever text or lock came last. */
void xbox_vr_row_help_at(int page, const char *label, const char *text)
{
    int at = 0, t;

    if (!label)
        return;
    while ((t = title_rows_next(page, NULL, label, &at)) >= 0)
        g_title_opt[t].help = text;
}

void xbox_vr_row_lock_at(int page, const char *label, const int *locked, const char *text)
{
    int at = 0, t;

    if (!label || !locked)
        return;
    while ((t = title_rows_next(page, NULL, label, &at)) >= 0)
        if (!g_title_opt[t].kind) {
            g_title_opt[t].lock = locked;
            g_title_opt[t].lock_text = text;
        }
}

void xbox_vr_page_shown_when(int page, const char *heading, const float *value, float equals)
{
    int at = 0, t;
    if (!heading || !value)
        return;
    while ((t = title_rows_next(page, heading, NULL, &at)) >= 0) {
        g_title_opt[t].when = value;
        g_title_opt[t].when_eq = equals;
    }
}

static const char *title_row_help(const char *label)
{
    int i;
    for (i = 0; i < g_row_helps; i++)
        if (!strcmp(g_row_help[i].label, label))
            return g_row_help[i].text;
    return NULL;
}

void xbox_vr_page_canvas(int page, const char *heading, const XboxVrShape *shapes,
                         const int *count, const char *caption)
{
    if (page < 0 || page >= TITLE_PAGES)
        return;
    g_canvas[page].set = 1;
    g_canvas[page].head = heading;
    g_canvas[page].caption = caption;
    g_canvas[page].shapes = shapes;
    g_canvas[page].count = count;
}

/* The title's work while the menu holds it (xbox_vr_set_menu_tick). */
static void (*g_menu_tick)(void);

void xbox_vr_set_menu_tick(void (*fn)(void))
{
    g_menu_tick = fn;
}

void vr_core_set_net_hooks(void (*tick)(void), void (*closed)(void), void (*kept)(void),
                           int (*live)(void))
{
    g_net_tick = tick;
    g_net_closed = closed;
    g_net_kept = kept;
    g_net_live = live;
}

int vr_core_menu_live(void)
{
    return S.menu_open && S.menu_live;
}

void xbox_vr_menu_allow_redraw(int ready)
{
    S.menu_redraw_ready = ready;
    if (!ready)
        S.menu_redraw = 0;
}

int xbox_vr_menu_redrawing(void)
{
    return S.menu_open && S.menu_redraw;
}

int vr_core_menu_shot_pending(void) { return g_menu_shot != 0; }

void vr_core_menu_tick(void)
{
    if (g_net_tick)
        g_net_tick();                   /* the NETWORK page's status and buttons */
    if (g_menu_tick)
        g_menu_tick();
}

const char *vr_core_menu_stored(const char *key)
{
    return menu_store_get(key);
}

int xbox_vr_menu_is_open(void)
{
    return S.menu_open;
}

/* Which of a title choice's names its value is. */
static int title_opt_at(int t)
{
    int k = (int)(*g_title_opt[t].value + 0.5f);
    return k < 0 ? 0 : k >= g_title_opt[t].nnames ? g_title_opt[t].nnames - 1 : k;
}

int vr_core_loose_2d(void) { return S.loose_2d; }
int vr_core_glow_ztest(void) { return S.glow_ztest; }


/* The pad button a Touch control presses in a level (vr_core_set_controls). */
static int touch_bound(int q)
{
    int lh = S.left_handed;

    switch (q) {
    case Q_RTRIG:  return lh ? bound(C_LTRIG) : B_RT;
    case Q_LTRIG:  return lh ? B_RT : bound(C_LTRIG);
    case Q_A:      return lh ? bound(C_X) : bound(C_A_TAP);
    case Q_B:      return lh ? bound(C_Y) : bound(C_B);
    case Q_X:      return lh ? bound(C_A_TAP) : bound(C_X);
    case Q_Y:      return lh ? bound(C_B) : bound(C_Y);
    case Q_RGRIP:  return bound(C_RGRIP);
    case Q_LGRIP:  return bound(C_LGRIP);
    case Q_RCLICK: return lh ? bound(C_LCLICK) : bound(C_RCLICK);
    case Q_LCLICK: return lh ? bound(C_RCLICK) : bound(C_LCLICK);
    case Q_MENU:   return bound(C_MENU);
    default:       return B_NONE;
    }
}

static int touch_down(const VrControls *c, int q)
{
    switch (q) {
    case Q_RTRIG:  return c->trigger[1] > 0.6f;
    case Q_LTRIG:  return c->trigger[0] > 0.6f;
    case Q_A:      return c->a;
    case Q_B:      return c->b;
    case Q_X:      return c->x;
    case Q_Y:      return c->y;
    case Q_RGRIP:  return c->squeeze[1] > 0.6f;
    case Q_LGRIP:  return c->squeeze[0] > 0.6f;
    case Q_RCLICK: return c->stick_click[1];
    case Q_LCLICK: return c->stick_click[0];
    case Q_MENU:   return c->menu;
    default:       return 0;
    }
}

static const char *pad_action(int b)
{
    if (b <= B_NONE || b >= B_COUNT)
        return "-";
    return g_action[b][0] ? g_action[b] : "-";
}

static const char *const k_levels[5] = { "Saver", "Low", "High", "Boost", "Auto" };
/* HAPTICS: how strong, Off .. Strong. */
static const char *const k_haptic_names[4] = { "Off", "Low", "Normal", "Strong" };
/* HOLD BREATH: off, or the rest after a breath held. */
static const int k_breath_rests[4] = { 0, 3, 5, 8 };
static const char *const k_breath_names[4] = { "Off", "3 s rest", "5 s rest", "8 s rest" };
static int breath_index(void)
{
    int k, at = 0;

    for (k = 1; k < 4; k++)
        if (abs(S.breath_rest - k_breath_rests[k]) < abs(S.breath_rest - k_breath_rests[at]))
            at = k;
    return at;
}
static const float k_haptic_gain[4] = { 0.0f, 0.5f, 1.0f, 1.6f };
static const char *const k_filter[4] = { "Off", "Normal", "Quality", "Auto" };
static const char *const k_off_low_high[3] = { "Off", "Low", "High" };
/* HEAT HAZE: VR's own (each flame's shimmer at it in the world, sharp in
 * each eye: d3d8_haze.c), the game's (its grid of screen cells, bent from a
 * copy of the screen), or none. */
static const char *const k_haze_modes[3] = { "Off", "VR", "Game" };
/* SPACEWARP: On is the runtime's frames made with no motion (the smooth
 * one in the headset); Motion gives it each pixel's motion -- the head's, the
 * camera's walking and turning (vr_openxr.c, sw_vectors); Motion B is the
 * same with the vectors' up and down the other way, until the headset says
 * which the runtime reads. */
static const char *const k_sw_modes[4] = { "Off", "On", "Motion", "Motion B" };
static const char *const k_fov_levels[5] = { "Off", "Low", "Medium", "High", "Auto" };
static const char *const k_spread_names[4] = { "Auto", "Aimed", "Game", "None" };
static const char *const k_gun_ammo_names[2] = { "Off", "On gun" };
static const char *const k_wrist_modes[3] = { "Off", "Raised", "Always" };
static const char *const k_wrist_sides[2] = { "Back", "Inside" };
static const char *const k_wrist_lowered[2] = { "Hidden", "In view" };
static const char *const k_wrist_hands[3] = { "Off hand", "Left", "Right" };
static const int k_snaps[4] = { 0, 30, 45, 90 };
static const int k_aniso[5] = { 1, 2, 4, 8, 16 };

/* The control a Touch control is, in a level (vr_core_set_controls), or -1
 * for the gun hand's trigger, which always fires. */
static int touch_control(int q)
{
    int lh = S.left_handed;

    switch (q) {
    case Q_RTRIG:  return lh ? C_LTRIG : -1;
    case Q_LTRIG:  return lh ? -1 : C_LTRIG;
    case Q_A:      return lh ? C_X : C_A_TAP;
    case Q_B:      return lh ? C_Y : C_B;
    case Q_X:      return lh ? C_A_TAP : C_X;
    case Q_Y:      return lh ? C_B : C_Y;
    case Q_RGRIP:  return C_RGRIP;
    case Q_LGRIP:  return C_LGRIP;
    case Q_RCLICK: return lh ? C_LCLICK : C_RCLICK;
    case Q_LCLICK: return lh ? C_RCLICK : C_LCLICK;
    case Q_MENU:   return C_MENU;
    default:       return -1;
    }
}

/* Which rows are the finer ones, folded under their section's "Show N
 * more" (page_items): what most players never need to touch, the presets
 * and the first rows of each section having set it already. A section is
 * never all of them (MY PRESETS, PERFORMANCE NOW, BIG SCREEN show). */
static int item_advanced(int item)
{
    switch (item) {
    case I_CROUCH_DEPTH:
    case I_SPREAD: case I_GUN_SWAY: case I_ARM_SWAY:
    case I_WRIST_ALONG: case I_WRIST_OUT: case I_WRIST_SIDE:
    case I_ANISO: case I_FOVEATION: case I_SUPERSAMPLE: case I_SHARPEN:
    case I_GLOWS: case I_LIGHT_POOLS: case I_LIGHT_SHADOWS: case I_AO:
    case I_VIS_CONTRAST: case I_VIS_COLOUR: case I_VIS_WARMTH: case I_HAZE:
        return 1;
    default:
        return item >= I_TITLE && item < I_TITLE + g_title_opts && g_title_opt[item - I_TITLE].adv;
    }
}

/* A page's rows as they are listed (page_items): the rows, the heading
 * above each, the heading the next row takes, and the advanced rows met.
 * Each heading starts a section (numbered in the page's order, sec_k); a
 * section's advanced rows are folded away until its "Show N more" button
 * (I_SEC_MORE + sec_k, after its rows) opens it (g_sec_open). */
#define SECTIONS_MAX 32
typedef struct {
    int *it;
    const char **sec;
    int n;
    const char *head;
    int adv_rows, adv_hidden;
    int page, sec_k;                    /* the section being listed */
    int sec_adv;                        /* ... its advanced rows */
    int all;                            /* every row, folded or not (PAGE DEFAULTS) */
} RowList;
static int g_page_adv_hidden;           /* the last page listed: its advanced rows left out */
static unsigned g_sec_open[P_COUNT];    /* each page's sections opened by "Show N more", by bit */
static int g_sec_adv[SECTIONS_MAX];     /* the last page listed: each section's advanced rows */
static int g_list_all;                  /* page_items lists folded rows too */

/* The rows a page can hold, less the three of the top bar after them. */
#define ROWS_LISTED (VR_MENU_ROWS - 3)

static int sec_folded(const RowList *r)
{
    return !r->all && r->sec_k < SECTIONS_MAX && !((g_sec_open[r->page] >> r->sec_k) & 1u);
}

static void rl_add(RowList *r, int item)
{
    if (r->n >= ROWS_LISTED)
        return;
    if (item >= I_TITLE && item < I_TITLE + g_title_opts) {
        int t = item - I_TITLE;
        if (g_title_opt[t].when && fabsf(*g_title_opt[t].when - g_title_opt[t].when_eq) > 0.5f)
            return;                     /* not in this mode (xbox_vr_page_shown_when) */
    }
    if (item_advanced(item)) {
        r->adv_rows++;
        r->sec_adv++;
        if (sec_folded(r)) {
            r->adv_hidden++;
            return;                     /* the heading waits for the next row shown */
        }
    }
    if (r->sec)
        r->sec[r->n] = r->head;
    r->head = NULL;
    r->it[r->n++] = item;
}

/* The section listed ends: its "Show N more" (or "Show fewer") button after
 * its rows, if it has advanced rows -- under its heading when every row of
 * it is folded away. */
static void rl_end_section(RowList *r)
{
    if (r->sec_k < SECTIONS_MAX) {
        g_sec_adv[r->sec_k] = r->sec_adv;
        if (r->sec_adv && !r->all && r->n < ROWS_LISTED) {
            if (r->sec)
                r->sec[r->n] = r->head;
            r->head = NULL;
            r->it[r->n++] = I_SEC_MORE + r->sec_k;
        }
    }
    r->sec_adv = 0;
}

/* A heading: the section before ends, and the next row shown starts this one. */
static void rl_head(RowList *r, const char *h)
{
    rl_end_section(r);
    r->sec_k++;
    r->head = h;
}

static const char *title_head(int t)
{
    return g_title_opt[t].heading ? g_title_opt[t].heading : "";
}

/* The title's rows at `where` under heading h, into the section being listed. */
static void rl_title_in(RowList *r, int where, const char *h)
{
    int t;
    for (t = 0; t < g_title_opts; t++)
        if (g_title_opt[t].play == where && !strcmp(title_head(t), h))
            rl_add(r, I_TITLE + t);
}

/* The title's rows at `where` as sections of their own, a section a heading,
 * in the order the headings first came; not those under a heading in `skip`
 * (NULL-terminated, or NULL), which the page has put in sections of its own. */
static void rl_title_cards(RowList *r, int where, const char *const *skip)
{
    int t, u, k;
    for (t = 0; t < g_title_opts; t++) {
        const char *h = title_head(t);
        int first = g_title_opt[t].play == where;
        for (u = 0; first && u < t; u++)
            if (g_title_opt[u].play == where && !strcmp(title_head(u), h))
                first = 0;              /* this heading's section is listed */
        for (k = 0; first && skip && skip[k]; k++)
            if (!strcmp(skip[k], h))
                first = 0;
        if (!first)
            continue;
        rl_head(r, h);
        rl_title_in(r, where, h);
    }
}

/* The title's FRAME RATE row (xbox_vr_menu_rate_choice), or -1: on GRAPHICS
 * with the frames it paces, not with the title's tests. */
static int title_rate_row(void)
{
    int t;
    for (t = 0; g_rate.value && t < g_title_opts; t++)
        if (g_title_opt[t].value == g_rate.value && !g_title_opt[t].kind)
            return t;
    return -1;
}

/* A page's rows, in the order the stick walks them, and the heading above
 * each (sec, NULL where there is none): the rail of pages (I_PAGE); the bar
 * of page actions, which stays put as the sections scroll (PAGE LOCK, PAGE
 * DEFAULTS); the page's sections; and last the top bar's RECENTRE, QUIT
 * GAME and RESUME (where the menu opens). Every page has the
 * bars' rows, so nothing is on one page alone that should be on all. */
static int page_items(int page, int *it, const char **sec)
{
    RowList r;
    int t, top;

    memset(&r, 0, sizeof r);
    r.it = it;
    r.sec = sec;
    r.page = page >= 0 && page < P_COUNT ? page : 0;
    r.all = g_list_all;
#define HEAD(h) rl_head(&r, (h))
#define ADD(i) rl_add(&r, (i))
    ADD(I_PAGE);
    ADD(I_PAGE_LOCK); ADD(I_PAGE_DEFAULTS);
    top = r.n;
    switch (page) {
    case P_GAME: {
        static const char *const own[] = { "CROUCHING", NULL };
        HEAD("TURNING");
        ADD(I_SNAP); ADD(I_TURN_SPEED); ADD(I_VIGNETTE);
        HEAD("MOVING");
        ADD(I_STEPS);
        HEAD("CROUCHING");              /* then the title's own crouching rows (its crouch button) */
        ADD(I_CROUCH);
        rl_title_in(&r, PLAY_AT + P_GAME, "CROUCHING");
        ADD(I_CROUCH_DEPTH);
        rl_title_cards(&r, PLAY_AT + P_GAME, own);
        break;
    }
    case P_CONTROLS: {
        static const char *const own[] = { "HANDS", NULL };
        HEAD("HANDS");
        ADD(I_HAND); ADD(I_SWAP_CROUCH); ADD(I_HAPTICS);
        rl_title_in(&r, PLAY_AT + P_CONTROLS, "HANDS");
        rl_title_cards(&r, PLAY_AT + P_CONTROLS, own);
        HEAD("BUTTONS");
        ADD(I_BUTTON_TEST); ADD(I_RESET_BINDS);
        break;
    }
    case P_GUN:
        HEAD("POSITION IN HAND");
        ADD(I_GUN_SCALE); ADD(I_GUN_ANGLE); ADD(I_GUN_FWD); ADD(I_GUN_UP); ADD(I_GUN_RIGHT);
        HEAD("HANDLING");
        ADD(I_TWO_HAND); ADD(I_BREATH); ADD(I_LASER); ADD(I_FLICK); ADD(I_PUNCH); ADD(I_GUN_MELEE);
        ADD(I_SPREAD); ADD(I_GUN_SWAY); ADD(I_ARM_SWAY);
        rl_title_cards(&r, PLAY_AT + P_GUN, NULL);     /* the title's own: throwing, reloading */
        /* (The scope's lens rows -- SCOPE LENS, UP and BACK -- are off the
         * page for now: the lens sits where the gun's eyepiece puts it.
         * vr_lens_scale, vr_lens_up and vr_lens_back still apply.) */
        break;
    case P_HUD: {
        static const char *const own[] = { "AHEAD", NULL };
        /* The title's own HUD where it is wanted: each hand's ammo counter
         * on its gun, the rest on a plane ahead. */
        HEAD("ON THE GUN");
        ADD(I_GUN_AMMO); ADD(I_AMMO_SIZE);
        if (S.wrist_slot[0].on || S.wrist_slot[1].on) {
            /* Only when the title puts something there. */
            HEAD("ON THE WRIST");
            ADD(I_WRIST_MODE);
            if (S.wrist_slot[0].on)
                ADD(I_WRIST_SIZE0);
            if (S.wrist_slot[1].on)
                ADD(I_WRIST_SIZE1);
            if (S.wrist_slot[0].on)
                ADD(I_WRIST_HAND0);
            if (S.wrist_slot[1].on)
                ADD(I_WRIST_HAND1);
            ADD(I_WRIST_LOWERED); ADD(I_WRIST_ALONG); ADD(I_WRIST_OUT); ADD(I_WRIST_SIDE);
        }
        HEAD("AHEAD OF YOU");
        ADD(I_HUD_DIST);
        rl_title_in(&r, PLAY_AT + P_HUD, "AHEAD");
        rl_title_cards(&r, PLAY_AT + P_HUD, own);
        break;
    }
    case P_PERF:
        /* GRAPHICS: the old PERFORMANCE and VISUALS pages, with the title's
         * FRAME RATE (it was on TESTS) beside the refresh rate it paces. */
        HEAD("PRESET");
        ADD(I_PERF_PRESET);
        HEAD("FRAMES");
        ADD(I_PERF_FPS);
        ADD(I_REFRESH);
        if ((t = title_rate_row()) >= 0)
            ADD(I_TITLE + t);
        ADD(I_SPACEWARP); ADD(I_DYNRES);
        HEAD("SHARPNESS");
        ADD(I_EYE_RES); ADD(I_MSAA); ADD(I_ANISO); ADD(I_FOVEATION); ADD(I_SUPERSAMPLE); ADD(I_SHARPEN);
        HEAD("LIGHTING");
        ADD(I_OWN_LIGHTS); ADD(I_GLOWS); ADD(I_LIGHT_POOLS); ADD(I_LIGHT_SHADOWS);
        if (!VR_AO_REMOVED)
            ADD(I_AO);
        HEAD("PICTURE");
        ADD(I_VIS_PRESET); ADD(I_VIS_BRIGHT); ADD(I_VIS_GAMMA); ADD(I_VIS_CONTRAST); ADD(I_VIS_COLOUR);
        ADD(I_VIS_WARMTH); ADD(I_HAZE);
        HEAD("MY PRESETS");
        ADD(I_PERF_SLOT); ADD(I_PERF_LOAD); ADD(I_PERF_SAVE);
        HEAD("PERFORMANCE NOW");
        ADD(I_PERF_EYES); ADD(I_PERF_TIME); ADD(I_PERF_RATE);
        break;
    case P_AUDIO: {
        static const char *const own[] = { "VOLUME", NULL };
        HEAD("VOLUME");                 /* the title's own volumes */
        rl_title_in(&r, PLAY_AT + P_AUDIO, "VOLUME");
        HEAD("SOUND AROUND YOU");
        ADD(I_ROOM);                    /* 3D sound itself is always on: no row (ears_setting) */
        rl_title_cards(&r, PLAY_AT + P_AUDIO, own);    /* its other sound rows: subtitles */
        break;
    }
    case P_SCREEN:
        HEAD("THIS MENU");
        ADD(I_MENU_SIZE); ADD(I_MENU_DIST); ADD(I_MENU_SHAPE);
        HEAD("BIG SCREEN");
        ADD(I_SCREEN_DIST); ADD(I_SCREEN_SIZE);
        rl_title_cards(&r, PLAY_AT + P_SCREEN, NULL);
        break;
    case P_PLAY:
    case P_TITLE:
    case P_TITLE2:
    case P_TITLE3:
    case P_TITLE4:
    case P_NET:
        rl_title_cards(&r, page == P_PLAY ? 1 : 2 + title_page_of(page), NULL);
        if (r.n == top && !r.adv_rows) {
            HEAD("");
            ADD(I_PLAY_NONE);
        }
        break;
    case P_SAVES:
        HEAD("SAVES ON THIS HEADSET");
        ADD(I_SAVE_PICK); ADD(I_SAVE_INFO); ADD(I_SAVE_DELETE);
        HEAD("DELETED SAVES");
        ADD(I_TRASH_PICK); ADD(I_TRASH_RESTORE);
        HEAD("BACKUPS");
        ADD(I_BACKUP_NOW); ADD(I_BACKUP_PICK); ADD(I_BACKUP_RESTORE);
        rl_title_cards(&r, PLAY_AT + P_SAVES, NULL);    /* the title's files: its maps, say */
        HEAD("");
        ADD(I_SAVES_HINT);
        break;
    case P_ABOUT:
        HEAD("THIS BUILD");
        ADD(I_ABOUT_NAME);
        if (recomp_build_by()[0])
            ADD(I_ABOUT_BY);
        ADD(I_ABOUT_VERSION); ADD(I_ABOUT_COMMIT); ADD(I_ABOUT_BUILT);
        if (update_repo())
            ADD(I_UPDATE);
        HEAD("IF SOMETHING GOES WRONG");
        if (getenv("RECOMP_LAST_CRASH"))
            ADD(I_ABOUT_CRASH);
        ADD(I_COLLECT_LOGS);
        break;
    case P_TESTS:
        /* DEVELOPER (vr_dev_menu=1): the old TESTS page and SpaceWarp's
         * motion modes. */
        HEAD("TOOLS");
        ADD(I_PERF_MEASURE);
        HEAD("THE GAME'S TESTS");
        for (t = 0; t < g_title_opts; t++)
            if (!g_title_opt[t].play && t != title_rate_row())
                ADD(I_TITLE + t);
        HEAD("RENDERER");
        ADD(I_SW_MODE); ADD(I_LOOSE_2D); ADD(I_GLOW_DIST); ADD(I_HIDE_PIECE);
        /* Rows that were on the players' pages for A/B tests and are settled
         * (only for testing, and unlikely ever to be turned off). A saved
         * choice still applies; here to try one the other way. */
        HEAD("SETTLED");
        ADD(I_LIGHTS_HALF); ADD(I_HUD_LAYER); ADD(I_RENDER_THREAD); ADD(I_DEVICE_THREAD);
        HEAD("CLOCKS");
        ADD(I_CPU); ADD(I_GPU);
        break;
    }
    rl_end_section(&r);
    g_page_adv_hidden = r.adv_hidden;
#undef ADD
#undef HEAD
    {
        static const int bar[3] = { I_RECENTRE, I_QUIT, I_RESUME };
        int k;
        for (k = 0; k < 3; k++) {
            if (sec)
                sec[r.n] = NULL;
            it[r.n++] = bar[k];
        }
    }
    return r.n;
}

/* A section's "Show N more" pressed: its rows unfolded, or folded again,
 * about the button, which stays highlighted. */
static void sec_more_toggle(int k)
{
    int it[VR_MENU_ROWS], n, j;

    if (k < 0 || k >= SECTIONS_MAX || S.menu_page < 0 || S.menu_page >= P_COUNT)
        return;
    g_sec_open[S.menu_page] ^= 1u << k;
    n = page_items(S.menu_page, it, NULL);
    for (j = 0; j < n; j++)
        if (it[j] == I_SEC_MORE + k)
            S.menu_sel = j;
    if (S.menu_sel >= n)
        S.menu_sel = n - 1;
    fprintf(stderr, "[VR] menu: page %s, section %d %s\n", page_name(S.menu_page), k,
            (g_sec_open[S.menu_page] >> k) & 1u ? "opened" : "folded");
}

/* How many of this page's rows ADVANCED SETTINGS leaves out now. */
static int adv_hidden_here(void)
{
    int it[VR_MENU_ROWS];

    page_items(S.menu_page, it, NULL);
    return g_page_adv_hidden;
}

/* ADVANCED SETTINGS (GENERAL, or a page's foot) to `on`: the rows come and
 * go about the highlighted one, which stays highlighted. */
static void menu_adv_set(int on)
{
    int it[VR_MENU_ROWS], n = page_items(S.menu_page, it, NULL), k;
    int item = S.menu_sel >= 0 && S.menu_sel < n ? it[S.menu_sel] : I_PAGE;

    S.menu_adv = on ? 1 : 0;
    menu_changed();
    n = page_items(S.menu_page, it, NULL);
    for (k = 0; k < n; k++)
        if (it[k] == item)
            S.menu_sel = k;
    if (S.menu_sel >= n)
        S.menu_sel = n - 1;
    fprintf(stderr, "[VR] menu: advanced settings %s\n", S.menu_adv ? "shown" : "hidden");
}

static int item_picks(int item)
{
    if ((item >= I_SEC_MORE && item <= I_SEC_MORE_END) || item == I_COLLECT_LOGS || item == I_UPDATE)
        return 1;                       /* a section's "Show N more"; COLLECT LOGS; UPDATE TO LATEST */
    if (item >= I_TITLE && item < I_TITLE + g_title_opts &&
        (g_title_opt[item - I_TITLE].kind == 2 || g_title_opt[item - I_TITLE].kind == 4))
        return 0;                       /* a line of the title's text, or its progress bar */
    if (item >= I_INFO && item < I_INFO + Q_COUNT)
        return touch_control(item - I_INFO) >= 0;      /* the fire trigger is fixed */
    return item < I_PERF_EYES;
}

/* A row: its label (left), its value (right; empty for an action) and a
 * note between them (a control's action in the game). */
static char g_note[16];
static char g_collect_said[VR_MENU_VALUE + 1];   /* COLLECT LOGS: what its last press did */
static double g_collect_at;
static char g_update_said[VR_MENU_VALUE + 1];    /* UPDATE TO LATEST: what the updater says */
static double g_update_at;                        /* ... when it was last asked */

/* The SAVES page's lists, read again when stale; each one's place kept
 * inside it. */
static void saves_fresh(void)
{
    int k;

    if (!g_sv.fresh) {
        vr_saves_scan();
        g_sv.fresh = 1;
    }
    for (k = 0; k < 3; k++) {
        int n = vr_saves_count(k);
        if (g_sv.at[k] >= n)
            g_sv.at[k] = n > 0 ? n - 1 : 0;
        if (g_sv.at[k] < 0)
            g_sv.at[k] = 0;
    }
}

/* A time as the page shows it: "1 Dec 14:05". */
static void saves_when(long long secs, char *out, size_t n)
{
    time_t t = (time_t)secs;
    struct tm *tm = secs > 0 ? localtime(&t) : NULL;

    if (!tm || !strftime(out, n, "%d %b %H:%M", tm))
        snprintf(out, n, "%s", "?");
    else if (out[0] == '0')
        memmove(out, out + 1, strlen(out));
}

/* A SAVES button's value: what its last press came to, for 4 s, or `armed`. */
static void saves_said(int item, char *value, size_t vn, const char *armed)
{
    if (armed && S.now - g_sv.armed_at < 4.0)
        snprintf(value, vn, "%s", armed);
    else if (g_sv.said_item == item && S.now - g_sv.said_at < 4.0)
        snprintf(value, vn, "%s", g_sv.said);
}

static void saves_say(int item, const char *what)
{
    g_sv.said_item = item;
    g_sv.said_at = S.now;
    g_sv.armed = 0;
    snprintf(g_sv.said, sizeof g_sv.said, "%s", what);
}

/* A SAVES button pressed: DELETE and RESTORE THIS BACKUP want a second
 * press within 4 s. */
static void saves_press(int item)
{
    int twice = item == I_SAVE_DELETE || item == I_BACKUP_RESTORE, r;

    saves_fresh();
    if (twice && !(g_sv.armed == item && S.now - g_sv.armed_at < 4.0)) {
        g_sv.armed = item;
        g_sv.armed_at = S.now;
        return;
    }
    g_sv.armed = 0;
    switch (item) {
    case I_SAVE_DELETE:
        if (!vr_saves_get(VR_SAVES_LIVE, g_sv.at[VR_SAVES_LIVE]))
            return;
        r = vr_saves_delete(g_sv.at[VR_SAVES_LIVE]);
        saves_say(item, r ? "deleted" : "failed");
        if (r)
            g_sv.at[VR_SAVES_DELETED] = 0;              /* the newest deleted: this one */
        break;
    case I_TRASH_RESTORE:
        if (!vr_saves_get(VR_SAVES_DELETED, g_sv.at[VR_SAVES_DELETED]))
            return;
        r = vr_saves_undelete(g_sv.at[VR_SAVES_DELETED]);
        saves_say(item, r > 0 ? "restored" : r < 0 ? "one is there" : "failed");
        break;
    case I_BACKUP_NOW:
        r = vr_saves_backup();
        saves_say(item, r ? "done" : "failed");
        if (r)
            g_sv.at[VR_SAVES_BACKUPS] = 0;              /* the newest: this one */
        break;
    case I_BACKUP_RESTORE:
        if (!vr_saves_get(VR_SAVES_BACKUPS, g_sv.at[VR_SAVES_BACKUPS]))
            return;
        r = vr_saves_restore(g_sv.at[VR_SAVES_BACKUPS]);
        saves_say(item, r ? "restored" : "failed");
        /* The list gained the backup made first: the one restored is next. */
        if (r && g_sv.at[VR_SAVES_BACKUPS] + 1 < vr_saves_count(VR_SAVES_BACKUPS))
            g_sv.at[VR_SAVES_BACKUPS]++;
        break;
    }
    saves_fresh();
}

static void item_text(int item, char *label, size_t ln, char *value, size_t vn)
{
    label[0] = value[0] = 0;
    g_note[0] = 0;
#define L(...) snprintf(label, ln, __VA_ARGS__)
#define V(...) snprintf(value, vn, __VA_ARGS__)
#define ONOFF(x) V("%s", (x) ? "On" : "Off")
    switch (item) {
    case I_PAGE:        L("%s", page_name(S.menu_page)); break;
    case I_RESUME:      L("Resume"); break;
    case I_PAGE_LOCK:   L("%s", page_locked() ? "Unlock page" : "Lock page"); break;
    case I_PAGE_DEFAULTS:
        L("Page defaults");
        if (page_locked())
            V("Locked");
        else if (g_defaults_page == S.menu_page && S.now - g_defaults_at < 4.0)
            V("%d changed", g_defaults_n);
        break;
    case I_RECENTRE:    L("Recentre"); break;
    case I_GUN_SCALE:   L("Gun size"); V("%.2f", S.gun_scale); break;
    case I_GUN_FWD:     L("Gun back"); V("%+.0f cm", S.gun_offset[2] * 100.0); break;
    case I_GUN_UP:      L("Gun up"); V("%+.0f cm", S.gun_offset[1] * 100.0); break;
    case I_GUN_RIGHT:   L("Gun right"); V("%+.0f cm", S.gun_offset[0] * 100.0); break;
    case I_GUN_ANGLE:   L("Gun angle"); V(S.gun_angle != 0.0 ? "%+.0f\xB0" : "%.0f\xB0", S.gun_angle); break;
    case I_SNAP:        L("Snap turn");
                        if (S.snap > 0) V("%d\xB0", S.snap); else V("Off");
                        break;
    case I_TURN_SPEED:  L("Turn speed"); V("%.0f\xB0/s", S.smooth_speed); break;
    case I_HUD_DIST:    L("HUD distance"); V("%.1f m", (double)S.hud_dist); break;
    case I_LOOSE_2D:    L("Other 2D"); V("%s", S.loose_2d ? "HUD plane" : "Flat"); break;
    case I_GLOW_DIST:   L("Glow distance"); V("%.0f m", S.glow_dist); break;
    case I_SCOPE_SIZE:  L("Scope lens"); V("%.0f%%", S.lens_scale * 100.0); break;
    case I_SCOPE_UP:    L("Scope up"); V("%+.1f cm", S.lens_up * 100.0); break;
    case I_SCOPE_BACK:  L("Scope back"); V("%+.1f cm", S.lens_back * 100.0); break;
    case I_SPREAD:      L("Shot spread"); V("%s", k_spread_names[S.spread & 3]); break;
    case I_GUN_AMMO:    L("Ammo on gun"); V("%s", k_gun_ammo_names[S.gun_ammo ? 1 : 0]); break;
    case I_HUD_LAYER:   L("HUD drawn"); V("%s", S.hud_layer ? "Own layer" : "In the scene"); break;
    case I_AMMO_SIZE:   L("Ammo counter size"); V("%.0f%%", S.gun_hud_mm / 0.5 * 100.0); break;
    case I_WRIST_MODE:  L("Wrist HUD"); V("%s", k_wrist_modes[S.wrist_mode % 3]); break;
    case I_WRIST_SIZE0:
    case I_WRIST_SIZE1: {
        int k = item - I_WRIST_SIZE0;
        L("%s size", S.wrist_slot[k].label);
        V("%.0f%%", S.wrist_scale[k] * 100.0);
        break;
    }
    case I_WRIST_ALONG: L("Along the arm"); V("%.0f cm", S.wrist_along * 100.0); break;
    case I_WRIST_OUT:   L("Above the wrist"); V("%.1f cm", S.wrist_out * 100.0); break;
    case I_WRIST_SIDE:  L("Wrist side"); V("%s", k_wrist_sides[S.wrist_side ? 1 : 0]); break;
    case I_WRIST_LOWERED: L("When lowered"); V("%s", k_wrist_lowered[S.wrist_lowered ? 1 : 0]); break;
    case I_WRIST_HAND0:
    case I_WRIST_HAND1: {
        int k = item - I_WRIST_HAND0;
        L("%s wrist", S.wrist_slot[k].label);
        V("%s", k_wrist_hands[S.wrist_hand[k] >= 0 && S.wrist_hand[k] <= 2 ? S.wrist_hand[k] : 0]);
        break;
    }
    case I_TWO_HAND:    L("Two-handed aim"); ONOFF(S.two_hand); break;
    case I_BREATH:      L("Hold breath"); V("%s", k_breath_names[breath_index()]); break;
    case I_LASER:       L("Laser sight"); ONOFF(S.laser); break;
    case I_FLICK:       L("Flick reload"); ONOFF(S.flick); break;
    case I_PUNCH:       L("Punch"); V("%s", S.punch ? "Motion" : "Button"); break;
    case I_GUN_MELEE:
        /* A gun thrown forward as a punch is hits what it meets (the title's
         * own hit, as its punch's): needs PUNCH's MOTION, which sees it. */
        L("Gun melee"); ONOFF(S.gun_melee);
        if (S.gun_melee && !S.punch)
            snprintf(g_note, sizeof g_note, "with Motion");
        break;
    case I_GUN_SWAY:    L("Gun sway"); ONOFF(S.gun_sway); break;
    case I_ARM_SWAY:    L("Arm sway"); ONOFF(S.arm_sway); break;
    case I_MENU_SHAPE:  L("Menu shape"); V("%s", S.menu_curved ? "Curved" : "Flat");
                        if (S.menu_curved && !vr_rt_menu_curves())
                            snprintf(g_note, sizeof g_note, "not supported");
                        break;
    case I_MENU_DIST:   L("Menu distance"); V("%.2f m", S.menu_dist); break;
    case I_MENU_SIZE:   L("Menu size"); V("%.0f%%", S.menu_scale * 100.0); break;
    case I_CROUCH:      L("Crouch in real life"); ONOFF(S.crouch_head); break;
    case I_STEPS:       L("Walk in your room to move"); ONOFF(S.steps); break;
    case I_ROOM:        L("Room echo"); ONOFF(S.room); break;
    case I_HAND:        L("Gun hand"); V("%s", S.left_handed ? "Left" : "Right"); break;
    case I_SWAP_CROUCH: L("Swap crouch and use"); ONOFF(crouch_swapped()); break;
    case I_SCREEN_DIST: L("Screen distance"); V("%.1f m", (double)S.screen_dist); break;
    case I_SCREEN_SIZE: L("Screen size"); V("%.0f\xB0", (double)S.screen_deg); break;
    case I_ADVANCED:    L("Advanced settings"); V("%s", S.menu_adv ? "Shown" : "Hidden"); break;
    case I_SEC_MORE: case I_SEC_MORE + 1: case I_SEC_MORE + 2: case I_SEC_MORE + 3:
    case I_SEC_MORE + 4: case I_SEC_MORE + 5: case I_SEC_MORE + 6: case I_SEC_MORE + 7:
    case I_SEC_MORE + 8: case I_SEC_MORE + 9: case I_SEC_MORE + 10: case I_SEC_MORE + 11:
    case I_SEC_MORE + 12: case I_SEC_MORE + 13: case I_SEC_MORE + 14: case I_SEC_MORE + 15:
    case I_SEC_MORE + 16: case I_SEC_MORE + 17: case I_SEC_MORE + 18: case I_SEC_MORE + 19:
    case I_SEC_MORE + 20: case I_SEC_MORE + 21: case I_SEC_MORE + 22: case I_SEC_MORE + 23:
    case I_SEC_MORE + 24: case I_SEC_MORE + 25: case I_SEC_MORE + 26: case I_SEC_MORE + 27:
    case I_SEC_MORE + 28: case I_SEC_MORE + 29: case I_SEC_MORE + 30: case I_SEC_MORE_END: {
        int k = item - I_SEC_MORE;
        if (S.menu_page >= 0 && S.menu_page < P_COUNT && ((g_sec_open[S.menu_page] >> k) & 1u))
            L("Show fewer");
        else
            L("Show %d more", g_sec_adv[k]);
        break;
    }
    case I_ADV_MORE: {
        int n = adv_hidden_here();
        if (S.menu_adv)
            L("Hide advanced settings");
        else
            L("Show %d advanced setting%s", n, n == 1 ? "" : "s");
        break;
    }
    case I_HAPTICS:     L("Controller rumble"); V("%s", k_haptic_names[S.haptics & 3]); break;
    case I_CROUCH_DEPTH:
        L("Crouch depth"); V("%.0f cm", S.crouch_depth * 100.0);
        if (S.stand_set && S.v.valid)
            snprintf(g_note, sizeof g_note, "now %.0f", (double)xbox_vr_head_drop() * 100.0);
        break;
    case I_VIS_PRESET:  L("Look"); V("%s", k_vis[S.vis_preset >= 0 && S.vis_preset < VIS_PRESETS ?
                                               S.vis_preset : VIS_CUSTOM].name); break;
    case I_VIS_BRIGHT:  L("Brightness"); V("%.0f%%", S.vis_bright * 100.0); break;
    case I_VIS_CONTRAST: L("Contrast"); V("%.0f%%", S.vis_contrast * 100.0); break;
    case I_VIS_COLOUR:  L("Colour"); V("%.0f%%", S.vis_colour * 100.0); break;
    case I_VIS_GAMMA:   L("Gamma"); V("%.2f", S.vis_gamma); break;
    case I_VIS_WARMTH:  L("Warmth"); V("%+.0f", S.vis_warmth * 100.0); break;
    case I_HAZE:        L("Heat haze"); V("%s", k_haze_modes[S.haze >= 0 && S.haze <= 2 ? S.haze : 1]); break;
    case I_VIGNETTE:    L("Comfort vignette"); V("%s", k_off_low_high[S.vignette >= 2 ? 2 : S.vignette]); break;
    case I_HIDE_PIECE:  L("Hide gun piece");
                        if (!S.hide_piece) V("Off");
                        else V("%s %d", S.hide_piece > 32 ? "Right" : "Left",
                               (S.hide_piece - 1) % 32 + 1);
                        break;
    case I_BUTTON_TEST: L("Button test"); break;
    case I_PERF_PRESET: {
        VrPerf p;
        L("Preset");
        V("%s", perf_at(S.perf_preset) >= 0 ? k_perf[perf_at(S.perf_preset)].name :
                S.perf_preset >= PERF_SLOT0 && S.perf_preset < PERF_CUSTOM ? "My preset" : "Custom");
        vr_rt_perf(&p);
        if ((p.eye_scale > 0.0f && fabs(p.eye_scale - S.eye_scale) > 0.05) ||
            (S.msaa_now && msaa_samples(S.msaa) != S.msaa_now))
            snprintf(g_note, sizeof g_note, "some at restart");
        break;
    }
    case I_PERF_SLOT:   L("My presets"); V("Slot %d", S.perf_slot_at + 1); break;
    case I_PERF_LOAD: {
        int k = S.perf_slot_at;
        if (S.perf_slot_set[k]) {
            char b[40];
            perf_brief(&S.perf_slot[k], b, sizeof b);
            L("Load %d: %s", k + 1, b);
        } else
            L("Slot %d is empty", k + 1);
        break;
    }
    case I_PERF_SAVE:
        L("Save these to slot %d", S.perf_slot_at + 1);
        saves_said(item, value, vn, NULL);
        break;
    case I_PERF_MEASURE:
        L("Measure settings");
        if (S.meas.on)
            V("%s", S.meas.step >= 0 ? "measuring" : "on closing");
        break;
    case I_RESET_BINDS: L("Reset controls"); break;
    case I_SHOT:        L("Screenshot");
                        if (g_menu_shots) V("%d saved", g_menu_shots);
                        break;
    case I_QUIT:        L("Quit game");
                        if (g_quit_armed_at > 0.0 && S.now - g_quit_armed_at < 4.0)
                            V("press again");
                        break;
    case I_EYE_RES: {
        VrPerf p;
        vr_rt_perf(&p);
        L("Eye resolution");
        V("%.1fx", S.eye_scale);
        if (p.eye_scale > 0.0f && fabs(p.eye_scale - S.eye_scale) > 0.05)
            snprintf(g_note, sizeof g_note, "after a restart");
        break;
    }
    case I_MSAA: {
        int want = msaa_samples(S.msaa);
        L("Anti-aliasing");
        if (want > 1) V("%dx MSAA", want); else V("Off");
        if (S.msaa_now && want != S.msaa_now)
            snprintf(g_note, sizeof g_note, "after a restart");
        else if (want > 1 && S.msaa_now == 1)
            snprintf(g_note, sizeof g_note, "not supported");
        break;
    }
    case I_REFRESH:     L("Refresh rate"); V("%.0f Hz", (double)S.want_refresh); break;
    case I_SPACEWARP:
    case I_SW_MODE:
        /* The runtime makes every other frame at 120 Hz with the game at
         * 60 (vr_openxr.c, sw_frame_wanted). Its extension is taken only
         * at the start, so turned on in a session started without it, it
         * waits for the next. GRAPHICS offers Off and On; the DEVELOPER
         * page's SPACEWARP MODE the motion-vector modes too. */
        L(item == I_SW_MODE ? "SpaceWarp mode" : "SpaceWarp"); V("%s", k_sw_modes[S.spacewarp >= 0 && S.spacewarp <= 3 ? S.spacewarp : 0]);
        if (S.spacewarp && !vr_rt_spacewarp_ready())
            snprintf(g_note, sizeof g_note, "next start");
        else if (S.spacewarp && rate_choice_get() == VR_RATE_FULL)
            snprintf(g_note, sizeof g_note, "use Steady 60");
        else if (S.spacewarp && S.want_refresh < 115.0f)
            snprintf(g_note, sizeof g_note, "at 120 Hz");
        break;
    case I_DYNRES: {
        /* The scene drawn smaller when the GPU falls behind, larger again
         * when it has room (vr_openxr.c, dynres_frame): the share of each
         * side it is drawn at now. */
        float k = vr_rt_dynres_scale();
        L("Dynamic resolution"); ONOFF(S.dynres);
        if (S.dynres && k > 0.0f && k < 0.995f)
            snprintf(g_note, sizeof g_note, "now %.0f%%", (double)k * 100.0);
        break;
    }
    case I_CPU:
    case I_GPU: {
        int lv = item == I_CPU ? S.cpu_level : S.gpu_level;
        VrPerf p;
        L(item == I_CPU ? "CPU level" : "GPU level");
        V("%s", k_levels[lv >= 0 && lv <= 4 ? lv : 4]);
        if (lv == 4) {
            /* Auto: the level it is at now. */
            int now;
            vr_rt_perf(&p);
            now = item == I_CPU ? p.cpu_now : p.gpu_now;
            if (now >= 0 && now < 4)
                snprintf(g_note, sizeof g_note, "now %s", k_levels[now]);
        }
        break;
    }
    case I_SUPERSAMPLE: L("Supersampling"); V("%s", k_filter[S.supersample % 3]); break;
    case I_SHARPEN:     L("Sharpening"); V("%s", k_filter[S.sharpen % 4]); break;
    case I_FOVEATION:
        L("Foveation"); V("%s", k_fov_levels[S.foveation]);
        if (S.foveation && !vr_rt_foveation_ok())
            snprintf(g_note, sizeof g_note, "not supported");
        else if (S.foveation && S.msaa_now > 1 && !vr_rt_foveation_msaa())
            snprintf(g_note, sizeof g_note, "off with AA");     /* the note holds 15 */
        break;
    case I_ANISO:       L("Texture filter");
                        if (S.aniso > 1) V("%dx", S.aniso); else V("Off");
                        break;
    case I_GLOWS:       L("Light glows"); ONOFF(S.glows_on);
                        if (S.glows_on && (g_shed & VR_SHED_GLOWS))
                            snprintf(g_note, sizeof g_note, "adaptive");
                        break;
    case I_OWN_LIGHTS:  L("Lights"); V("%s", S.own_lights ? "VR" : "Game"); break;
    case I_LIGHT_POOLS: L("Light pools"); ONOFF(S.light_pools);
                        if (S.light_pools && (g_shed & VR_SHED_POOLS))
                            snprintf(g_note, sizeof g_note, "off for now");
                        break;
    case I_LIGHT_SHADOWS: L("Light shadows"); ONOFF(S.light_shadows);
                        if (S.light_shadows && (g_shed & (VR_SHED_SHADOWS | VR_SHED_POOLS)))
                            snprintf(g_note, sizeof g_note, "off for now");
                        break;
    case I_RENDER_THREAD: L("Render thread"); ONOFF(S.render_thread);
                        if ((S.render_thread != 0) != (rhi_thread_on() != 0))
                            snprintf(g_note, sizeof g_note, "next start");
                        break;
    case I_DEVICE_THREAD: L("Device thread"); ONOFF(S.device_thread);
                        if ((S.device_thread != 0) != (xbox_D3D8DeviceThreadOn() != 0))
                            snprintf(g_note, sizeof g_note, "next start");
                        break;
    case I_LIGHTS_HALF: L("Half-res lights"); ONOFF(S.lights_half);
                        if (S.lights_half && xbox_D3D8LightsHalfState() < 0)
                            snprintf(g_note, sizeof g_note, "not supported");
                        break;
    case I_AO:          L("Ambient occlusion"); V("%s", k_off_low_high[S.ao >= 2 ? 2 : S.ao]);
                        if (S.ao > 0 && (g_shed & VR_SHED_AO))
                            snprintf(g_note, sizeof g_note, "off for now");
                        break;
    case I_PERF_FPS: {
        VrPerf p;
        vr_rt_perf(&p);
        L("Last gameplay");
        if (p.game_fps > 0.0f)
            V("%.1f fps / %.0f Hz", (double)p.game_fps, (double)p.game_hz);
        else
            V("Waiting for play");
        break;
    }
    case I_PERF_EYES: {
        VrPerf p;
        vr_rt_perf(&p);
        L("Eyes now"); V("%ux%u %.0f Hz", p.eye_w, p.eye_h, (double)p.refresh);
        break;
    }
    case I_PERF_TIME: {
        VrPerf p;
        vr_rt_perf(&p);
        L("Game / wait"); V("%.1f / %.1f ms", (double)p.title_ms, (double)p.wait_ms);
        break;
    }
    case I_PLAY_NONE:   L("Nothing to set for this game"); break;
    case I_SAVE_PICK: {
        const VrSave *s = vr_saves_get(VR_SAVES_LIVE, g_sv.at[VR_SAVES_LIVE]);
        L("Save");
        if (s)
            V("%s", s->name[0] ? s->name : "(no name)");
        else
            V("%s", "none");
        if (s && vr_saves_count(VR_SAVES_LIVE) > 1)
            snprintf(g_note, sizeof g_note, "%d of %d", g_sv.at[VR_SAVES_LIVE] + 1,
                     vr_saves_count(VR_SAVES_LIVE));
        break;
    }
    case I_SAVE_INFO: {
        const VrSave *s = vr_saves_get(VR_SAVES_LIVE, g_sv.at[VR_SAVES_LIVE]);
        char t[24];
        L("Last saved");
        if (s) {
            saves_when(s->when, t, sizeof t);
            V("%s", s->count ? t : "empty");
            snprintf(g_note, sizeof g_note, "%s", s->id);
        }
        break;
    }
    case I_SAVE_DELETE:
        L("Delete this save");
        saves_said(item, value, vn, g_sv.armed == item ? "press again" : NULL);
        break;
    case I_TRASH_PICK: {
        const VrSave *s = vr_saves_get(VR_SAVES_DELETED, g_sv.at[VR_SAVES_DELETED]);
        char t[24];
        L("Deleted");
        if (s) {
            V("%s", s->name[0] ? s->name : "(no name)");
            saves_when(s->deleted, t, sizeof t);
            snprintf(g_note, sizeof g_note, "%s", t);
        } else
            V("%s", "none");
        break;
    }
    case I_TRASH_RESTORE:
        L("Restore it");
        saves_said(item, value, vn, NULL);
        break;
    case I_BACKUP_NOW:
        L("Back up all saves now");
        saves_said(item, value, vn, NULL);
        break;
    case I_BACKUP_PICK: {
        const VrSave *s = vr_saves_get(VR_SAVES_BACKUPS, g_sv.at[VR_SAVES_BACKUPS]);
        char t[24];
        L("Backup");
        if (s) {
            saves_when(s->when, t, sizeof t);
            V("%s", s->when ? t : s->folder);
            snprintf(g_note, sizeof g_note, "%d save%s", s->count, s->count == 1 ? "" : "s");
        } else
            V("%s", "none");
        break;
    }
    case I_BACKUP_RESTORE:
        L("Restore this backup");
        saves_said(item, value, vn, g_sv.armed == item ? "press again" : NULL);
        break;
    case I_SAVES_HINT:  L("Restart the game after changes"); break;
    case I_ABOUT_NAME:
        L("Name"); V("%s", recomp_build_name()[0] ? recomp_build_name() : "Not stamped");
        break;
    case I_ABOUT_BY:
        L("By"); V("%s", recomp_build_by());
        break;
    case I_ABOUT_VERSION:
        L("Version"); V("%s", recomp_build_version()[0] ? recomp_build_version() : "-");
        break;
    case I_ABOUT_COMMIT:
        L("Commit"); V("%s", recomp_build_commit()[0] ? recomp_build_commit() : "-");
        break;
    case I_ABOUT_BUILT:
        L("Built"); V("%s", recomp_build_date()[0] ? recomp_build_date() : "-");
        break;
    case I_ABOUT_CRASH:
        L("Last run"); V("Crashed");
        break;
    case I_COLLECT_LOGS:
        L("Collect logs");
        if (g_collect_said[0] && S.now - g_collect_at < 8.0)
            V("%s", g_collect_said);
        break;
    case I_UPDATE:
        L("Update to latest");
        if (S.now - g_update_at > 0.25) {           /* the updater works on a thread of its own */
            vr_rt_update(NULL, 0, g_update_said, sizeof g_update_said);
            g_update_at = S.now;
        }
        if (g_update_said[0])
            V("%s", g_update_said);
        break;
    case I_PERF_RATE: {
        /* What the frames were doing when the menu opened: at the
         * headset's rate, or held (the title's FRAME RATE choice, and
         * what its Auto last chose). */
        VrPerf p;
        vr_rt_perf(&p);
        L("GPU / frames");
        V("%.1f ms / %s", (double)p.gpu_ms, xbox_vr_world_paced() ? "Full" : "Steady");
        break;
    }
    default:
        if (item >= I_INFO && item < I_INFO + Q_COUNT) {
            /* A Touch control: what it does in the game, and the pad
             * button it presses (picked with the stick). */
            int q = item - I_INFO, b = touch_bound(q), c = touch_control(q);
            const char *act = pad_action(b);
            L("%s", k_touch[q].name);
            if (act[0] != '-')
                snprintf(g_note, sizeof g_note, "%s", act);
            V("%s%s", k_pad_names[b], c >= 0 && S.bind_menu[c] ? " *" : "");
        } else if (item >= I_TITLE && item < I_TITLE + g_title_opts) {
            int t = item - I_TITLE;
            float v = *g_title_opt[t].value;
            L("%s", title_row_name(g_title_opt[t].label));
            if (title_opt_locked(t))
                V("%s", title_opt_locked(t));
            else if (g_title_opt[t].kind)
                V("%s", g_title_opt[t].text ? g_title_opt[t].text : "");
            else if (g_title_opt[t].names)
                V("%s", g_title_opt[t].names[title_opt_at(t)]);
            else if (g_title_opt[t].lo == 0.0f && g_title_opt[t].hi == 1.0f && g_title_opt[t].step == 1.0f)
                ONOFF(v > 0.5f);
            else
                V("%g", (double)v);
        }
        break;
    }
#undef ONOFF
#undef L
#undef V
}

/* What each page is for, shown when the rail of pages is highlighted. */
static const char *const k_page_help[P_COUNT] = {
    [P_GAME] = "How you turn, move about the room and crouch: snap or smooth turning, the vignette that "
               "eases motion sickness, and crouching for real or with a button.",
    [P_CONTROLS] = "Which hand holds the gun, the crouch and use buttons, how strongly the controllers "
                   "rumble, and a test that names what each button does.",
    [P_GUN] = "Where the gun sits in your hand, how the guns handle, and the scope's picture.",
    [P_AUDIO] = "How loud the music and the sound are, sound that comes from around you, and the "
                "subtitles.",
    [P_SCREEN] = "The size, distance and shape of this menu's panel, and of the big screen that the game's "
                 "menus, loading and cutscenes are shown on.",
    [P_HUD] = "The game's own displays, moved onto you: the ammo count on the gun, a part of the HUD on the "
              "wrist, the rest on a plane ahead.",
    [P_PERF] = "How sharp the picture is against how hard the headset works: a preset, the frames, "
               "resolution, lighting, the picture's look, and presets of your own.",
    [P_PLAY] = "The game's own rules, as it offers them.",
    [P_TITLE] = "The game's own extras.", [P_TITLE2] = "The game's own extras.",
    [P_TITLE3] = "The game's own extras.", [P_TITLE4] = "The game's own extras.",
    [P_NET] = "Playing with others over the network: host here, or join a host by its address.",
    [P_SAVES] = "The game's saves on this headset: delete one (it can be restored), or back them all up.",
    [P_ABOUT] = "Which build this is: its version, the change it was made from and when. The same is "
                "under the help on every page.",
    [P_TESTS] = "Tools for finding out what costs what, the game's tests and the renderer's experiments. "
                "Shown with vr_dev_menu=1 in vr_menu.conf.",
};

/* What a row of the toolkit's does, in a sentence or three. */
static const char *item_help(int item)
{
    switch (item) {
    case I_RESUME:      return "Closes the menu and goes back to the game, where it stopped. B does the same.";
    case I_PAGE_LOCK:   return "Stops this page's settings being changed by accident. While it is locked (amber) "
                               "nothing on the page changes and its buttons do nothing, but you can still turn "
                               "the page, show more rows, recentre or quit. Select it again "
                               "to unlock. Each page has its own lock, kept from one session to the next.";
    case I_PAGE_DEFAULTS: return "Puts every setting on this page back to its default: as the game starts with "
                                 "nothing changed in this menu (the headset's own preset on GRAPHICS). Folded "
                                 "rows too. Nothing happens while the page is locked.";
    case I_RECENTRE:    return "Turns the game to face the way you face now, and puts this menu back in front of you "
                               "if it was moved.";
    case I_SNAP:        return "The right stick turns you in steps instead of smoothly. Steps are easier on the "
                               "stomach; smooth turning, at the turn speed, feels more natural once you are used to it.";
    case I_TURN_SPEED:  return "How fast the right stick turns you when snap turn is off.";
    case I_VIGNETTE:    return "Darkens the edges of your view while the sticks move or turn you, which eases "
                               "motion sickness for many.";
    case I_CROUCH:      return "Crouching in the room crouches in the game.";
    case I_STEPS:       return "Stepping or leaning in the room moves you in the game, and its walls stop you "
                               "as they stop the stick: your head cannot go into them. Off: your head moves "
                               "freely about where you stand, and can look through walls.";
    case I_ROOM:        return "Each level gets the echo of its kind of place: stone halls and factories "
                               "ring, the open air hardly at all. Off: dry, as the game was made.";
    case I_CROUCH_DEPTH: return "How far your head drops below standing before the game crouches. The note "
                               "shows how far down it is now.";
    case I_HAPTICS:     return "How strongly the controllers rumble.";
    case I_SHOT:        return "Saves the paused picture, as the left eye sees it, beside the game.";
    case I_QUIT:        return "Ends the game. Press it twice within four seconds: progress since the last "
                               "save is lost, as when a console is switched off.";
    case I_MENU_SHAPE:  return "Flat, or curved round you so every part of the panel is as far away as its "
                               "middle. Takes effect when the menu next opens.";
    case I_MENU_DIST:   return "How far ahead of you the panel opens. Its text stays the same size: Size "
                               "makes it bigger or smaller. Takes effect when the menu next opens.";
    case I_MENU_SIZE:   return "How big the panel and its text look, whatever its distance.";
    case I_GUN_SCALE:   return "The gun's size in your hand.";
    case I_GUN_FWD:     return "Moves the gun forward or back in your hand.";
    case I_GUN_UP:      return "Moves the gun up or down in your hand.";
    case I_GUN_RIGHT:   return "Moves the gun left or right in your hand.";
    case I_GUN_ANGLE:   return "Tips the gun up or down in your hand. If it points too high with your wrist "
                               "straight, go below zero. Shots, laser and scope follow it.";
    case I_SCOPE_SIZE:  return "How big the scope's picture is on the gun's sight.";
    case I_SCOPE_UP:    return "Moves the scope's picture up or down on the gun.";
    case I_SCOPE_BACK:  return "Moves the scope's picture forward or back along the gun.";
    case I_SPREAD:      return "How much of a gun's own random spread its shots keep. Aimed: as the game's "
                               "aiming has them. Game: as fired from the hip. None: none. Auto picks for each gun.";
    case I_TWO_HAND:    return "Hold the gun with both hands: the other hand near it steadies the aim.";
    case I_BREATH:      return "With a scope up, hold the gun hand's stick in to hold your breath: the aim "
                               "steadies for up to 3 seconds, to a heartbeat. Then a rest before the next.";
    case I_LASER:       return "A laser from the gun to where it is aimed: from each gun, with two.";
    case I_FLICK:       return "Flick the gun to reload it.";
    case I_PUNCH:       return "Motion: punch with your hand. Button: the game's own punch, from its button.";
    case I_GUN_MELEE:   return "A gun thrust forward hits what it meets, as a punch does. Needs Punch set to Motion.";
    case I_GUN_SWAY:    return "The game's own bob and sway of the gun as you walk.";
    case I_ARM_SWAY:    return "The game's own bob and sway of your fists as you walk.";
    case I_GUN_AMMO:    return "The gun's ammo count shown on the gun itself.";
    case I_HUD_LAYER:   return "Own layer: the HUD, ammo and wrist stay sharp, even at 120 Hz. Scene: "
                               "drawn into the game's picture.";
    case I_AMMO_SIZE:   return "How big the ammo count on the gun is.";
    case I_WRIST_MODE:  return "Parts of the game's HUD on your wrist: off, shown when you raise the wrist to "
                               "look at it, or always.";
    case I_WRIST_SIZE0:
    case I_WRIST_SIZE1: return "How big this part of the HUD is on the wrist.";
    case I_WRIST_ALONG: return "How far along the arm from the wrist it sits.";
    case I_WRIST_OUT:   return "How far above the wrist it floats.";
    case I_WRIST_SIDE:  return "On the back of the wrist, as a watch, or on its inside.";
    case I_WRIST_LOWERED: return "With the wrist lowered: hidden, or still shown.";
    case I_WRIST_HAND0:
    case I_WRIST_HAND1: return "Which wrist this part of the HUD is on: the hand without the gun, the left, or "
                               "the right.";
    case I_HUD_DIST:    return "How far ahead the rest of the game's HUD floats.";
    case I_VIS_PRESET:  return "A look for the whole picture. Changing a row below by hand makes it Custom.";
    case I_VIS_BRIGHT:  return "Lifts or lowers the whole picture.";
    case I_VIS_CONTRAST: return "The difference between the dark and the bright.";
    case I_VIS_COLOUR:  return "How strong the colours are, from grey to vivid.";
    case I_VIS_GAMMA:   return "Above 1 lifts the dark parts of the picture without washing out the bright ones.";
    case I_VIS_WARMTH:  return "Shifts the colours toward orange, or toward blue.";
    case I_HAZE:        return "The shimmer over flames: the headset's own, sharp at the flame in each eye; the "
                               "game's, bent across the picture; or none.";
    case I_PERF_PRESET: return "Ready-made sets. Quest 3 and Quest 2 are the headsets' own: this page and how "
                               "frames are paced (Steady 60, SpaceWarp). Changing a row by hand makes it Custom.";
    case I_PERF_SLOT:   return "Four slots for sets of your own.";
    case I_PERF_LOAD:   return "Puts back the settings kept in this slot.";
    case I_PERF_SAVE:   return "Keeps the settings as they are now in this slot.";
    case I_EYE_RES:     return "How many pixels each eye's picture has, against the headset's own. Higher is "
                               "sharper and costs more. Takes effect after a restart.";
    case I_MSAA:        return "Smooths jagged edges, at a cost in GPU time. Takes effect after a restart.";
    case I_REFRESH:     return "How many pictures a second the headset shows.";
    case I_SPACEWARP:   return "At 120 Hz with the game held to a steady 60, the headset makes every other "
                               "picture itself, so the game draws half as many.";
    case I_SW_MODE:     return "SpaceWarp with its motion-vector modes, kept for testing. Motion also tells the "
                               "headset how each pixel moves; Motion B has the vectors' up and down the other way.";
    case I_SWAP_CROUCH: return "Crouch on X and use on the left stick's click, instead of the other way round.";
    case I_HAND:        return "Which hand holds the gun. The buttons swap with it, so the gun hand always has "
                               "the same ones.";
    case I_SCREEN_DIST: return "How far away the screen is that the game's menus and cutscenes are shown on.";
    case I_SCREEN_SIZE: return "How wide that screen is, as an angle of your view.";
    case I_ADVANCED:    return "Shows the finer settings on every page. A page that has any also has a row at "
                               "its foot that does the same.";
    case I_ADV_MORE:    return "Shows the finer settings on every page, or hides them again. GENERAL has the "
                               "same switch.";
    case I_DYNRES:      return "Draws the scene smaller while the GPU falls behind, and back up when it has room.";
    case I_SUPERSAMPLE: return "The headset's own smoothing of the picture as it shows it.";
    case I_SHARPEN:     return "Auto sharpens reduced-resolution play when the headset has room.";
    case I_ANISO:       return "Keeps textures sharp at a slant: floors and walls into the distance.";
    case I_FOVEATION:   return "Auto adjusts peripheral detail to GPU load and keeps the centre sharp. "
                               "Use 1x anti-aliasing for foveation.";
    case I_CPU:         return "How fast the headset runs its CPU. Higher costs battery and heat; Auto lets the "
                               "headset decide.";
    case I_GPU:         return "How fast the headset runs its GPU. Higher costs battery and heat; Auto lets the "
                               "headset decide.";
    case I_GLOWS:       return "The glow round lights.";
    case I_OWN_LIGHTS:  return "VR: the glows redrawn for the headset, at each light in the world. Game: the "
                               "game's own.";
    case I_LIGHT_POOLS: return "Lights light what is round them: pools of light on floors and walls.";
    case I_LIGHT_SHADOWS: return "Shadows from those lights.";
    case I_AO:          return "Darkens corners and creases, where light would not reach.";
    case I_RENDER_THREAD: return "The renderer's own work on a second processor core, beside the game's. On by "
                                 "default on a Quest. Takes effect the next time the game is started.";
    case I_DEVICE_THREAD: return "The work of turning the game's draws into the renderer's, on a processor core "
                                 "of its own beside the game's: for levels with many players. On by default "
                                 "on a Quest. Takes effect the next time the game is started.";
    case I_LIGHTS_HALF: return "Light pools and shadows worked out at half the size, then put "
                               "on the picture: much less work for the GPU. Off: worked out at the full "
                               "size, a little crisper round what stands in front of a lit wall.";
    case I_PERF_EYES: case I_PERF_TIME: case I_PERF_RATE:
                        return "What the headset is doing now: its eyes' pictures, the time a game frame takes, "
                               "and how the frames are paced.";
    case I_SEC_MORE: case I_SEC_MORE + 1: case I_SEC_MORE + 2: case I_SEC_MORE + 3:
    case I_SEC_MORE + 4: case I_SEC_MORE + 5: case I_SEC_MORE + 6: case I_SEC_MORE + 7:
    case I_SEC_MORE + 8: case I_SEC_MORE + 9: case I_SEC_MORE + 10: case I_SEC_MORE + 11:
    case I_SEC_MORE + 12: case I_SEC_MORE + 13: case I_SEC_MORE + 14: case I_SEC_MORE + 15:
    case I_SEC_MORE + 16: case I_SEC_MORE + 17: case I_SEC_MORE + 18: case I_SEC_MORE + 19:
    case I_SEC_MORE + 20: case I_SEC_MORE + 21: case I_SEC_MORE + 22: case I_SEC_MORE + 23:
    case I_SEC_MORE + 24: case I_SEC_MORE + 25: case I_SEC_MORE + 26: case I_SEC_MORE + 27:
    case I_SEC_MORE + 28: case I_SEC_MORE + 29: case I_SEC_MORE + 30: case I_SEC_MORE_END:
                        return "Shows this section's finer settings, which most players never need to touch. "
                               "Select it again to fold them away.";
    case I_BUTTON_TEST: return "Shows what each Touch control presses in the game as you press it. Hold any "
                               "control to leave.";
    case I_RESET_BINDS: return "Forgets any controls remapped in the VR menu's own settings: each goes back to "
                               "the settings file's, or the game's.";
    case I_SAVE_PICK:   return "The game's saves on this headset. The stick steps through them.";
    case I_SAVE_INFO:   return "When this save was last written.";
    case I_SAVE_DELETE: return "Moves this save into Deleted, where it can be restored. Press it twice.";
    case I_TRASH_PICK:  return "Saves deleted here, newest first.";
    case I_TRASH_RESTORE: return "Puts this deleted save back.";
    case I_BACKUP_NOW:  return "Copies every save into a new backup.";
    case I_BACKUP_PICK: return "The backups made, newest first.";
    case I_BACKUP_RESTORE: return "Puts every save back as it was in this backup. Press it twice.";
    case I_SAVES_HINT:  return "The game reads its saves when it starts: restart it after a change here.";
    case I_ABOUT_NAME:  return "What this build is called. A build made by hand, not as a release, is not stamped.";
    case I_ABOUT_BY:    return "Who made this build.";
    case I_ABOUT_VERSION: return "This build's version.";
    case I_ABOUT_COMMIT: return "The change in the project's history this build was made from: quote it when "
                                "reporting a problem.";
    case I_ABOUT_BUILT: return "When this build was made.";
    case I_ABOUT_CRASH: {
        static char t[256];
        snprintf(t, sizeof t, "The last time the game ran, it crashed. Its report, %s, and that run's log, "
                 "xboxrecomp.1.log, are in the app's files folder (Android/data/org.ts2vr.timesplitters2/files). "
                 "Collect logs copies them into one folder to send.", getenv("RECOMP_LAST_CRASH"));
        return t;
    }
    case I_UPDATE:
        return "Looks for a newer release of this game's VR build on GitHub (the address at the foot of the menu). "
               "If there is one, a window shows what changed since your version; nothing is downloaded until "
               "you press Install. The headset asks you to confirm the install. Your saves and settings stay. "
               "Needs the internet.";
    case I_COLLECT_LOGS:
        return "Copies the game's logs, crash reports and settings into one new folder, reports/<date and time>, "
               "in the app's files folder, to copy off the headset and send with a report of a problem. "
               "Nothing is sent from the headset.";
    case I_LOOSE_2D:    return "Where the game's other flat pictures are drawn: flat on the scene, or on the "
                               "HUD's plane.";
    case I_GLOW_DIST:   return "How far away lights still glow.";
    case I_HIDE_PIECE:  return "Hides one piece of the gun's model at a time, to find which piece is which.";
    case I_PERF_MEASURE: return "When the menu closes, plays a few seconds with each setting in turn and logs "
                               "what each costs.";
    default:
        if (item >= I_INFO && item < I_INFO + Q_COUNT)
            return touch_control(item - I_INFO) >= 0
                       ? "The game pad's button this control presses. The stick changes it; a star marks one "
                         "you changed."
                       : "The gun hand's trigger always fires.";
        return NULL;
    }
}

/* The right-hand column: the highlighted row, or the page. */
static void menu_about(int item, int page, VrMenuView *out)
{
    const char *help = NULL;
    char label[VR_MENU_CHARS + 1], value[VR_MENU_VALUE + 1];

    if (item == I_PAGE) {
        snprintf(out->about_title, sizeof out->about_title, "%s", page_name(page));
        if (title_page_of(page) >= 0 && g_title_page[title_page_of(page)][0])
            help = g_title_page_about[title_page_of(page)];
        else
            help = k_page_help[page];
        snprintf(out->about, sizeof out->about, "%s The grips turn the page.", help ? help : "");
        return;
    }
    item_text(item, label, sizeof label, value, sizeof value);
    snprintf(out->about_title, sizeof out->about_title, "%s", label);
    if (item >= I_TITLE && item < I_TITLE + g_title_opts)
        help = g_title_opt[item - I_TITLE].help ? g_title_opt[item - I_TITLE].help
                                                : title_row_help(g_title_opt[item - I_TITLE].label);
    else
        help = item_help(item);
    snprintf(out->about, sizeof out->about, "%s", help ? help : "");
    if (item != I_RESUME)
        snprintf(out->about_now, sizeof out->about_now, "%s", value);
}

/* How a row is drawn (VR_CTL_*), and what its control shows. */
static void item_ctl(int item, VrMenuView *out, int i)
{
    double lo = 0.0, hi = 1.0, v = 0.0;
    int k;

/* The option set (`at`) is worked out before the options are copied, with
 * a counter of the macro's own: TEXTURE FILTER and SNAP TURN pass an `at`
 * made from `k`, which the copying loop used to leave at the count, so
 * their controls always showed the last option (16x) or the first (Off)
 * whatever was set, while the value beside them was right. */
#define OPTS(names, count, at) do { \
        int at_ = (at), o_; \
        out->nopt[i] = (count) < VR_MENU_OPTS ? (count) : VR_MENU_OPTS; \
        for (o_ = 0; o_ < out->nopt[i]; o_++) \
            snprintf(out->opt[i][o_], sizeof out->opt[i][o_], "%s", (names)[o_]); \
        out->cur[i] = at_; out->ctl[i] = VR_CTL_CHOICE; } while (0)
#define SLIDE(x, a, b) do { v = (x); lo = (a); hi = (b); out->ctl[i] = VR_CTL_SLIDER; } while (0)
#define SWITCH(x) do { out->on[i] = !!(x); out->ctl[i] = VR_CTL_TOGGLE; } while (0)
    out->ctl[i] = VR_CTL_TEXT;
    if (item >= I_SEC_MORE && item <= I_SEC_MORE_END) {
        out->ctl[i] = VR_CTL_BUTTON;    /* a section's "Show N more" */
        return;
    }
    switch (item) {
    case I_PAGE:        out->ctl[i] = VR_CTL_PAGE; break;
    case I_RESUME:      out->ctl[i] = VR_CTL_RESUME; break;
    case I_RECENTRE: case I_SHOT: case I_QUIT: case I_BUTTON_TEST: case I_RESET_BINDS: case I_ADV_MORE:
    case I_COLLECT_LOGS: case I_UPDATE:
    case I_PERF_LOAD: case I_PERF_SAVE: case I_PERF_MEASURE:
    case I_SAVE_DELETE: case I_TRASH_RESTORE: case I_BACKUP_NOW: case I_BACKUP_RESTORE:
        out->ctl[i] = VR_CTL_BUTTON;
        if (item == I_QUIT || item == I_SAVE_DELETE)
            out->tint[i] = 0xE0464Fu;   /* red: it ends something */
        break;
    case I_ABOUT_CRASH:
        out->rgb[i] = 0xF0A040u;        /* amber: worth a look */
        break;
    case I_PAGE_LOCK:
        out->ctl[i] = VR_CTL_BUTTON;
        out->on[i] = page_locked();
        if (out->on[i])
            out->tint[i] = 0xF0A040u;   /* amber while locked */
        break;
    case I_PAGE_DEFAULTS:
        out->ctl[i] = VR_CTL_BUTTON;
        if (page_locked())
            out->rgb[i] = 0x6B7480u;    /* dim: it does nothing while locked */
        break;
    case I_SAVE_PICK: case I_TRASH_PICK: case I_BACKUP_PICK:
        out->ctl[i] = VR_CTL_CHOICE;    /* no options: the value between arrows */
        out->nopt[i] = 0;
        break;
    case I_PERF_PRESET: {
        const char *n[PERF_BUILT + 1];
        for (k = 0; k < PERF_BUILT; k++)
            n[k] = k_perf[k].name;
        n[PERF_BUILT] = S.perf_preset >= PERF_SLOT0 && S.perf_preset < PERF_CUSTOM ? "Mine" : "Custom";
        OPTS(n, PERF_BUILT + 1, perf_at(S.perf_preset) >= 0 ? perf_at(S.perf_preset) : PERF_BUILT);
        break;
    }
    case I_PERF_SLOT: {
        static const char *const n[PERF_SLOTS] = { "Slot 1", "Slot 2", "Slot 3", "Slot 4" };
        OPTS(n, PERF_SLOTS, S.perf_slot_at);
        break;
    }
    case I_SNAP: {
        static const char *const n[4] = { "Off", "30\xB0", "45\xB0", "90\xB0" };
        for (k = 0; k < 4 && k_snaps[k] != S.snap; k++)
            ;
        OPTS(n, 4, k < 4 ? k : 0);
        break;
    }
    case I_VIGNETTE:    OPTS(k_off_low_high, 3, S.vignette >= 2 ? 2 : S.vignette); break;
    case I_AO:          OPTS(k_off_low_high, 3, S.ao >= 2 ? 2 : S.ao); break;
    case I_SPREAD:      OPTS(k_spread_names, 4, S.spread & 3); break;
    case I_GUN_AMMO:    OPTS(k_gun_ammo_names, 2, S.gun_ammo ? 1 : 0); break;
    case I_HUD_LAYER: {
        static const char *const n[2] = { "Scene", "Own layer" };
        OPTS(n, 2, S.hud_layer ? 1 : 0);
        break;
    }
    case I_PUNCH: {
        static const char *const n[2] = { "Button", "Motion" };
        OPTS(n, 2, S.punch ? 1 : 0);
        break;
    }
    case I_GUN_MELEE:   SWITCH(S.gun_melee); break;
    case I_OWN_LIGHTS: {
        static const char *const n[2] = { "Game", "VR" };
        OPTS(n, 2, S.own_lights ? 1 : 0);
        break;
    }
    case I_LOOSE_2D: {
        static const char *const n[2] = { "Flat", "HUD plane" };
        OPTS(n, 2, S.loose_2d ? 1 : 0);
        break;
    }
    case I_MSAA: {
        static const char *const n[3] = { "Off", "2x", "4x" };
        int m = msaa_samples(S.msaa);
        OPTS(n, 3, m == 4 ? 2 : m == 2 ? 1 : 0);
        break;
    }
    case I_CPU:         OPTS(k_levels, 5, S.cpu_level >= 0 && S.cpu_level <= 4 ? S.cpu_level : 4); break;
    case I_GPU:         OPTS(k_levels, 5, S.gpu_level >= 0 && S.gpu_level <= 4 ? S.gpu_level : 4); break;
    case I_SUPERSAMPLE: OPTS(k_filter, 3, S.supersample % 3); break;
    case I_SHARPEN:     OPTS(k_filter, 4, S.sharpen % 4); break;
    case I_FOVEATION:   OPTS(k_fov_levels, 5, S.foveation); break;
    case I_ANISO: {
        static const char *const n[5] = { "Off", "2x", "4x", "8x", "16x" };
        for (k = 0; k < 5 && k_aniso[k] < S.aniso; k++)
            ;
        OPTS(n, 5, k < 5 ? k : 4);
        break;
    }
    case I_REFRESH: {
        VrPerf p;
        int at = 0;
        vr_rt_perf(&p);
        out->ctl[i] = VR_CTL_CHOICE;            /* the value between arrows, unless ... */
        if (p.nrates > 0 && p.nrates <= VR_MENU_OPTS) {
            out->nopt[i] = p.nrates;
            for (k = 0; k < p.nrates; k++) {
                snprintf(out->opt[i][k], sizeof out->opt[i][k], "%.0f Hz", (double)p.rates[k]);
                if (fabs(p.rates[k] - S.want_refresh) < 0.5)
                    at = k;
            }
            out->cur[i] = at;
        }
        break;
    }
    case I_VIS_PRESET: case I_HIDE_PIECE:
        out->ctl[i] = VR_CTL_CHOICE;            /* too many to show: the value between arrows */
        break;
    case I_MENU_SHAPE: {
        static const char *const n[2] = { "Flat", "Curved" };
        OPTS(n, 2, S.menu_curved ? 1 : 0);
        break;
    }
    case I_MENU_DIST:   SLIDE(S.menu_dist, 0.6, 1.6); break;
    case I_MENU_SIZE:   SLIDE(S.menu_scale, 0.7, 1.3); break;
    case I_CROUCH:      SWITCH(S.crouch_head); break;
    case I_STEPS:       SWITCH(S.steps); break;
    case I_ROOM:        SWITCH(S.room); break;
    case I_SPACEWARP:   OPTS(k_sw_modes, 2, S.spacewarp ? 1 : 0); break;
    case I_SW_MODE:     OPTS(k_sw_modes, 4, S.spacewarp >= 0 && S.spacewarp <= 3 ? S.spacewarp : 0); break;
    case I_SWAP_CROUCH: SWITCH(crouch_swapped()); break;
    case I_HAND: {
        static const char *const n[2] = { "Right", "Left" };
        OPTS(n, 2, S.left_handed ? 1 : 0);
        break;
    }
    case I_ADVANCED: {
        static const char *const n[2] = { "Hidden", "Shown" };
        OPTS(n, 2, S.menu_adv ? 1 : 0);
        break;
    }
    case I_SCREEN_DIST: SLIDE(S.screen_dist, 1.0, 6.0); break;
    case I_SCREEN_SIZE: SLIDE(S.screen_deg, 30.0, 110.0); break;
    case I_DYNRES:      SWITCH(S.dynres); break;
    case I_HAPTICS:     OPTS(k_haptic_names, 4, S.haptics & 3); break;
    case I_CROUCH_DEPTH: SLIDE(S.crouch_depth, 0.15, 0.60); break;
    case I_TWO_HAND:    SWITCH(S.two_hand); break;
    case I_BREATH:      OPTS(k_breath_names, 4, breath_index()); break;
    case I_LASER:       SWITCH(S.laser); break;
    case I_FLICK:       SWITCH(S.flick); break;
    case I_GUN_SWAY:    SWITCH(S.gun_sway); break;
    case I_ARM_SWAY:    SWITCH(S.arm_sway); break;
    case I_GLOWS:       SWITCH(S.glows_on); break;
    case I_LIGHT_POOLS: SWITCH(S.light_pools); break;
    case I_LIGHT_SHADOWS: SWITCH(S.light_shadows); break;
    case I_LIGHTS_HALF: SWITCH(S.lights_half); break;
    case I_RENDER_THREAD: SWITCH(S.render_thread); break;
    case I_DEVICE_THREAD: SWITCH(S.device_thread); break;
    case I_TURN_SPEED:  SLIDE(S.smooth_speed, 30.0, 360.0); break;
    case I_HUD_DIST:    SLIDE(S.hud_dist, 0.5, 4.0); break;
    case I_AMMO_SIZE:   SLIDE(S.gun_hud_mm, 0.25, 1.0); break;
    case I_WRIST_MODE:  OPTS(k_wrist_modes, 3, S.wrist_mode % 3); break;
    case I_WRIST_SIZE0: SLIDE(S.wrist_scale[0], 0.5, 2.0); break;
    case I_WRIST_SIZE1: SLIDE(S.wrist_scale[1], 0.5, 2.0); break;
    case I_WRIST_ALONG: SLIDE(S.wrist_along, 0.0, 0.20); break;
    case I_WRIST_OUT:   SLIDE(S.wrist_out, 0.0, 0.08); break;
    case I_WRIST_SIDE:  OPTS(k_wrist_sides, 2, S.wrist_side ? 1 : 0); break;
    case I_WRIST_LOWERED: OPTS(k_wrist_lowered, 2, S.wrist_lowered ? 1 : 0); break;
    case I_WRIST_HAND0: OPTS(k_wrist_hands, 3, S.wrist_hand[0] >= 0 && S.wrist_hand[0] <= 2 ? S.wrist_hand[0] : 0); break;
    case I_WRIST_HAND1: OPTS(k_wrist_hands, 3, S.wrist_hand[1] >= 0 && S.wrist_hand[1] <= 2 ? S.wrist_hand[1] : 0); break;
    case I_GUN_SCALE:  SLIDE(S.gun_scale, 0.5, 2.0); break;
    case I_GUN_FWD:     SLIDE(S.gun_offset[2], -0.3, 0.3); break;
    case I_GUN_UP:      SLIDE(S.gun_offset[1], -0.3, 0.3); break;
    case I_GUN_RIGHT:   SLIDE(S.gun_offset[0], -0.3, 0.3); break;
    case I_GUN_ANGLE:   SLIDE(S.gun_angle, -GUN_ANGLE_MAX, GUN_ANGLE_MAX); break;
    case I_SCOPE_SIZE:  SLIDE(S.lens_scale, 0.3, 4.0); break;
    case I_SCOPE_UP:    SLIDE(S.lens_up, -0.15, 0.15); break;
    case I_SCOPE_BACK:  SLIDE(S.lens_back, -0.3, 0.3); break;
    case I_VIS_BRIGHT:  SLIDE(S.vis_bright, 0.5, 1.6); break;
    case I_VIS_CONTRAST: SLIDE(S.vis_contrast, 0.5, 1.6); break;
    case I_VIS_COLOUR:  SLIDE(S.vis_colour, 0.0, 2.0); break;
    case I_VIS_GAMMA:   SLIDE(S.vis_gamma, 0.5, 2.0); break;
    case I_VIS_WARMTH:  SLIDE(S.vis_warmth, -1.0, 1.0); break;
    case I_HAZE:        OPTS(k_haze_modes, 3, S.haze >= 0 && S.haze <= 2 ? S.haze : 1); break;
    case I_EYE_RES:     SLIDE(S.eye_scale, 0.6, 1.5); break;
    case I_GLOW_DIST:   SLIDE(S.glow_dist, 1.0, 30.0); break;
    default:
        if (item >= I_INFO && item < I_INFO + Q_COUNT) {
            if (touch_control(item - I_INFO) >= 0)
                out->ctl[i] = VR_CTL_CHOICE;    /* the pad button between arrows */
        } else if (item >= I_TITLE && item < I_TITLE + g_title_opts) {
            int t = item - I_TITLE;
            if (title_opt_locked(t))
                ;                               /* out of use: a line, its text */
            else if (g_title_opt[t].kind == 1)
                out->ctl[i] = VR_CTL_BUTTON;
            else if (g_title_opt[t].kind == 3) {
                out->ctl[i] = VR_CTL_CHOICE;    /* the title's text between arrows */
                out->nopt[i] = 0;
            } else if (g_title_opt[t].kind == 4) {
                float f = g_title_opt[t].frac ? *g_title_opt[t].frac : 0.0f;
                out->ctl[i] = VR_CTL_PROGRESS;
                out->frac[i] = f < 0.0f ? 0.0f : f > 1.0f ? 1.0f : f;
            } else if (g_title_opt[t].kind)
                ;                               /* a line: text */
            else if (g_title_opt[t].names && g_title_opt[t].nnames > VR_MENU_OPTS)
                out->ctl[i] = VR_CTL_CHOICE;    /* too many to show: the name between arrows */
            else if (g_title_opt[t].names)
                OPTS(g_title_opt[t].names, g_title_opt[t].nnames, title_opt_at(t));
            else if (g_title_opt[t].lo == 0.0f && g_title_opt[t].hi == 1.0f && g_title_opt[t].step == 1.0f)
                SWITCH(*g_title_opt[t].value > 0.5f);
            else {
                SLIDE(*g_title_opt[t].value, g_title_opt[t].lo, g_title_opt[t].hi);
                out->arrows[i] = g_title_opt[t].stepper;
            }
        }
        break;
    }
    if (out->ctl[i] == VR_CTL_SLIDER && hi > lo) {
        out->frac[i] = (float)clampd((v - lo) / (hi - lo), 0.0, 1.0);
        out->frac0[i] = lo < 0.0 && hi > 0.0 ? (float)(-lo / (hi - lo)) : 0.0f;
    }
#undef OPTS
#undef SLIDE
#undef SWITCH
}

/* A row as one line, for the log. */
static void item_row(int item, char *out, size_t n)
{
    char label[VR_MENU_CHARS + 1], value[VR_MENU_VALUE + 1];

    item_text(item, label, sizeof label, value, sizeof value);
    {
        char *d;
        while ((d = strchr(value, '\xB0')) != NULL)       /* the degree sign, for the log */
            *d = 'd';
    }
    if (value[0])
        snprintf(out, n, "%s: %s", label, value);
    else
        snprintf(out, n, "%s", label);
}

static int menu_item(void)
{
    int it[VR_MENU_ROWS], n = page_items(S.menu_page, it, NULL);
    return S.menu_sel >= 0 && S.menu_sel < n ? it[S.menu_sel] : I_PAGE;
}

static void menu_page(int dir)
{
    int k;
    for (k = 0; k < P_COUNT; k++) {
        S.menu_page = (S.menu_page + dir + P_COUNT) % P_COUNT;
        if (page_shown(S.menu_page))
            break;
    }
    fprintf(stderr, "[VR] menu: page %s\n", page_name(S.menu_page));
}

/* The controls back to the title's (or the settings file's): what the
 * CONTROLS page of earlier builds changed is forgotten. */
/* SWAP CROUCH AND USE: the left controller's X and the left stick's click
 * trade what they press (by default use and crouch). On while each presses
 * what the other does when nothing is remapped; turned on or off, the two
 * are remapped like any control (kept as vr_bind_x and vr_bind_lclick, and
 * forgotten by RESET CONTROLS). */
static int bind_default(int c)
{
    return S.config_set[c] ? S.config_bind[c] : S.title_bind[c] >= 0 ? S.title_bind[c] : k_controls[c].def;
}

static int crouch_swapped(void)
{
    return S.bind[C_X] == bind_default(C_LCLICK) && S.bind[C_LCLICK] == bind_default(C_X) &&
           bind_default(C_X) != bind_default(C_LCLICK);
}

static void crouch_swap_set(int on)
{
    static const int c[2] = { C_X, C_LCLICK };
    int i;

    if (on == crouch_swapped())
        return;
    for (i = 0; i < 2; i++) {
        S.bind[c[i]] = bind_default(on ? c[1 - i] : c[i]);
        S.bind_set[c[i]] = 1;
        S.bind_menu[c[i]] = 1;
    }
    menu_changed();
    fprintf(stderr, "[VR] menu: crouch and use %s\n", on ? "swapped" : "as they were");
}

static void binds_reset(void)
{
    int i;

    for (i = 0; i < C_COUNT; i++) {
        if (!S.bind_menu[i])
            continue;
        S.bind_menu[i] = 0;
        S.bind_set[i] = S.config_set[i];
        S.bind[i] = S.config_set[i] ? S.config_bind[i]
                  : S.title_bind[i] >= 0 ? S.title_bind[i] : k_controls[i].def;
    }
    binds_unshare();
    menu_changed();
    fprintf(stderr, "[VR] menu: controls reset\n");
}

/* PAGE LOCK (so that a setting is not changed by accident, as heat haze
 * was): what a locked page still lets through -- turning the page, showing
 * its hidden rows, the lock itself, the buttons that change no setting
 * (RECENTRE, and QUIT, which asks twice), and the pickers that
 * only choose which save is shown. No value changes and no other button
 * acts: PAGE DEFAULTS, the saves' DELETE and RESTORE, the presets' LOAD and
 * SAVE, the game's own buttons. */
static int lock_lets(int item)
{
    if (!page_locked() || (item >= I_SEC_MORE && item <= I_SEC_MORE_END))
        return 1;                       /* showing a section's rows changes nothing */
    switch (item) {
    case I_PAGE: case I_RESUME: case I_PAGE_LOCK: case I_ADV_MORE:
    case I_RECENTRE: case I_SHOT: case I_QUIT:
    case I_SAVE_PICK: case I_TRASH_PICK: case I_BACKUP_PICK:
        return 1;
    default:
        return 0;
    }
}

static void lock_held(int item);

static void page_lock_toggle(void)
{
    S.page_locks ^= 1u << S.menu_page;
    menu_changed();
    fprintf(stderr, "[VR] menu: page %s %s\n", page_name(S.menu_page), page_locked() ? "locked" : "unlocked");
}

/* One row back to its default (g_def; a title's row to the value the title
 * gave it): 1 when that changed it, and the log says to what. */
static int item_default(int item)
{
    char before[VR_MENU_CHARS + VR_MENU_VALUE + 4], after[VR_MENU_CHARS + VR_MENU_VALUE + 4];
    const struct VrCoreState *d = &g_def;

    item_row(item, before, sizeof before);
    switch (item) {
    case I_GUN_SCALE:     S.gun_scale = d->gun_scale; break;
    case I_GUN_FWD:       S.gun_offset[2] = d->gun_offset[2]; break;
    case I_GUN_UP:        S.gun_offset[1] = d->gun_offset[1]; break;
    case I_GUN_RIGHT:     S.gun_offset[0] = d->gun_offset[0]; break;
    case I_GUN_ANGLE:     S.gun_angle = d->gun_angle; break;
    case I_SNAP:          S.snap = d->snap; break;
    case I_TURN_SPEED:    S.smooth_speed = d->smooth_speed; break;
    case I_VIS_PRESET:    S.vis_preset = d->vis_preset; break;
    case I_VIS_BRIGHT:    S.vis_bright = d->vis_bright; break;
    case I_VIS_CONTRAST:  S.vis_contrast = d->vis_contrast; break;
    case I_VIS_COLOUR:    S.vis_colour = d->vis_colour; break;
    case I_VIS_GAMMA:     S.vis_gamma = d->vis_gamma; break;
    case I_VIS_WARMTH:    S.vis_warmth = d->vis_warmth; break;
    case I_HAZE:          S.haze = d->haze; break;
    case I_HUD_DIST:      S.hud_dist = d->hud_dist; break;
    case I_LOOSE_2D:      S.loose_2d = d->loose_2d; break;
    case I_GLOW_DIST:     S.glow_dist = d->glow_dist; break;
    case I_SCOPE_SIZE:    S.lens_scale = d->lens_scale; break;
    case I_SCOPE_UP:      S.lens_up = d->lens_up; break;
    case I_SCOPE_BACK:    S.lens_back = d->lens_back; break;
    case I_SPREAD:        S.spread = d->spread; break;
    case I_GUN_AMMO:      S.gun_ammo = d->gun_ammo; break;
    case I_HUD_LAYER:     S.hud_layer = d->hud_layer; break;
    case I_AMMO_SIZE:     S.gun_hud_mm = d->gun_hud_mm; break;
    case I_WRIST_MODE:    S.wrist_mode = d->wrist_mode; break;
    case I_WRIST_SIZE0:   S.wrist_scale[0] = d->wrist_scale[0]; break;
    case I_WRIST_SIZE1:   S.wrist_scale[1] = d->wrist_scale[1]; break;
    case I_WRIST_ALONG:   S.wrist_along = d->wrist_along; break;
    case I_WRIST_OUT:     S.wrist_out = d->wrist_out; break;
    case I_WRIST_SIDE:    S.wrist_side = d->wrist_side; break;
    case I_WRIST_LOWERED: S.wrist_lowered = d->wrist_lowered; break;
    case I_WRIST_HAND0:   S.wrist_hand[0] = d->wrist_hand[0]; break;
    case I_WRIST_HAND1:   S.wrist_hand[1] = d->wrist_hand[1]; break;
    case I_TWO_HAND:      S.two_hand = d->two_hand; break;
    case I_BREATH:        S.breath_rest = d->breath_rest; break;
    case I_LASER:         S.laser = d->laser; break;
    case I_FLICK:         S.flick = d->flick; break;
    case I_PUNCH:         S.punch = d->punch; break;
    case I_GUN_MELEE:     S.gun_melee = d->gun_melee; break;
    case I_GUN_SWAY:      S.gun_sway = d->gun_sway; break;
    case I_ARM_SWAY:      S.arm_sway = d->arm_sway; break;
    case I_MENU_SHAPE:    S.menu_curved = d->menu_curved; break;
    case I_MENU_DIST:     S.menu_dist = d->menu_dist; break;
    case I_MENU_SIZE:     S.menu_scale = d->menu_scale; break;
    case I_CROUCH:        S.crouch_head = d->crouch_head; break;
    case I_STEPS:         S.steps = d->steps; break;
    case I_ROOM:          S.room = d->room; break;
    case I_SPACEWARP:
    case I_SW_MODE:       S.spacewarp = d->spacewarp; break;
    case I_HAND:          S.left_handed = d->left_handed; break;
    case I_SWAP_CROUCH:   crouch_swap_set(0); break;
    case I_SCREEN_DIST:   S.screen_dist = d->screen_dist; break;
    case I_SCREEN_SIZE:   S.screen_deg = d->screen_deg; break;
    case I_DYNRES:        S.dynres = d->dynres; break;
    case I_HAPTICS:       S.haptics = d->haptics; break;
    case I_CROUCH_DEPTH:  S.crouch_depth = d->crouch_depth; break;
    case I_VIGNETTE:      S.vignette = d->vignette; break;
    case I_HIDE_PIECE:    S.hide_piece = d->hide_piece; S.piece_said = 0; break;
    case I_EYE_RES:       S.eye_scale = d->eye_scale; break;
    case I_MSAA:          S.msaa = d->msaa; break;
    case I_REFRESH:       S.want_refresh = d->want_refresh; break;
    case I_CPU:           S.cpu_level = d->cpu_level; break;
    case I_GPU:           S.gpu_level = d->gpu_level; break;
    case I_SUPERSAMPLE:   S.supersample = d->supersample; break;
    case I_SHARPEN:       S.sharpen = d->sharpen; break;
    case I_FOVEATION:     S.foveation = d->foveation; break;
    case I_ANISO:         S.aniso = d->aniso; break;
    case I_PERF_PRESET:   S.perf_preset = d->perf_preset; break;
    case I_PERF_SLOT:     S.perf_slot_at = d->perf_slot_at; break;
    case I_GLOWS:         S.glows_on = d->glows_on; break;
    case I_OWN_LIGHTS:    S.own_lights = d->own_lights; break;
    case I_LIGHT_POOLS:   S.light_pools = d->light_pools; break;
    case I_LIGHT_SHADOWS: S.light_shadows = d->light_shadows; break;
    case I_AO:            S.ao = d->ao; break;
    case I_LIGHTS_HALF:   S.lights_half = d->lights_half; break;
    case I_RENDER_THREAD: S.render_thread = d->render_thread; break;
    case I_DEVICE_THREAD: S.device_thread = d->device_thread; break;
    case I_ADVANCED:
        if (S.menu_adv != d->menu_adv)
            menu_adv_set(d->menu_adv);  /* keeps the highlight on its row */
        break;
    default:
        if (item >= I_TITLE && item < I_TITLE + g_title_opts) {
            /* A value the menu keeps; not the title's own (it keeps those
             * itself), nor one out of use for now. */
            int t = item - I_TITLE;
            float v = g_title_opt[t].def;
            if (g_title_opt[t].kind || g_title_opt[t].nokeep || title_opt_locked(t))
                return 0;
            *g_title_opt[t].value = v < g_title_opt[t].lo ? g_title_opt[t].lo :
                                    v > g_title_opt[t].hi ? g_title_opt[t].hi : v;
            break;
        }
        return 0;                       /* a button, a line: nothing to put back */
    }
    item_row(item, after, sizeof after);
    if (!strcmp(before, after))
        return 0;
    fprintf(stderr, "[VR] menu: default: %s\n", after);
    return 1;
}

/* PAGE DEFAULTS: every row of the page back to its default, those ADVANCED
 * SETTINGS hides too, and those the page holds but does not show now (the
 * wrist's while the title puts nothing there, the title's shown only in
 * another mode). Not while the page is locked (lock_lets). */
static void page_defaults(void)
{
    static const int wrist[] = { I_WRIST_MODE, I_WRIST_SIZE0, I_WRIST_SIZE1, I_WRIST_HAND0, I_WRIST_HAND1,
                                 I_WRIST_LOWERED, I_WRIST_ALONG, I_WRIST_OUT, I_WRIST_SIDE };
    static unsigned char seen[I_INFO + Q_COUNT];
    int it[VR_MENU_ROWS], n, k, t, where, changed = 0;

    memset(seen, 0, sizeof seen);
    g_list_all = 1;
    n = page_items(S.menu_page, it, NULL);
    g_list_all = 0;
#define ONE(i) do { int i_ = (i); if (i_ >= 0 && i_ < (int)sizeof seen && !seen[i_]) { \
        seen[i_] = 1; changed += item_default(i_); } } while (0)
    for (k = 0; k < n; k++)
        ONE(it[k]);
    if (S.menu_page == P_HUD)
        for (k = 0; k < (int)(sizeof wrist / sizeof wrist[0]); k++)
            ONE(wrist[k]);
    switch (S.menu_page) {
    case P_PLAY:  where = 1; break;
    case P_TESTS: where = 0; break;
    case P_PERF: case P_ABOUT: where = -1; break;
    default:      where = title_page_of(S.menu_page) >= 0 ? 2 + title_page_of(S.menu_page)
                        : PLAY_AT + S.menu_page; break;
    }
    for (t = 0; where >= 0 && t < g_title_opts; t++)
        if (g_title_opt[t].play == where && (where || t != title_rate_row()))
            ONE(I_TITLE + t);
#undef ONE
    if (changed) {
        menu_changed();
        S.gen++;                        /* the eyes' matrices may change (gun, HUD) */
    }
    g_defaults_at = S.now;
    g_defaults_page = S.menu_page;
    g_defaults_n = changed;
    fprintf(stderr, "[VR] menu: page %s back to its defaults (%d row(s) changed)\n", page_name(S.menu_page),
            changed);
}

/* What made the next menu_change, said with it in the log ("[VR] menu:
 * Preset: Quest 2 (A)"): set by each way a value is changed, cleared after.
 * The Preset once went from Quest 3 back to Quest 2 fifteen seconds after
 * it was set, and GAME SOUNDS off as the menu opened, neither meant, and
 * the log could not say which input did it. */
static const char *g_change_by;

static void menu_change(int dir)
{
    char row[VR_MENU_CHARS + VR_MENU_VALUE + 4];
    int k, item = menu_item();
    const char *by = g_change_by;

    g_change_by = NULL;

    if (!lock_lets(item)) {
        lock_held(item);
        return;
    }
    if (item == I_SAVE_PICK || item == I_TRASH_PICK || item == I_BACKUP_PICK) {
        int k = item == I_SAVE_PICK ? VR_SAVES_LIVE : item == I_TRASH_PICK ? VR_SAVES_DELETED
              : VR_SAVES_BACKUPS, n;
        saves_fresh();
        n = vr_saves_count(k);
        if (n > 0)
            g_sv.at[k] = (g_sv.at[k] + dir + n) % n;
        g_sv.armed = 0;
        return;
    }
    switch (item) {
    case I_PAGE:      menu_page(dir); return;
    case I_GUN_SCALE: S.gun_scale = clampd(S.gun_scale + 0.05 * dir, 0.5, 2.0); break;
    case I_GUN_FWD:   S.gun_offset[2] = clampd(S.gun_offset[2] + 0.01 * dir, -0.3, 0.3); break;
    case I_GUN_UP:    S.gun_offset[1] = clampd(S.gun_offset[1] + 0.01 * dir, -0.3, 0.3); break;
    case I_GUN_RIGHT: S.gun_offset[0] = clampd(S.gun_offset[0] + 0.01 * dir, -0.3, 0.3); break;
    case I_GUN_ANGLE: S.gun_angle = clampd(S.gun_angle + dir, -GUN_ANGLE_MAX, GUN_ANGLE_MAX); break;
    case I_SNAP:
        for (k = 0; k < 4 && k_snaps[k] != S.snap; k++)
            ;
        S.snap = k_snaps[((k < 4 ? k : 0) + dir + 4) % 4];
        break;
    case I_TURN_SPEED: S.smooth_speed = clampd(S.smooth_speed + 15.0 * dir, 30.0, 360.0); break;
    case I_VIS_PRESET:
        S.vis_preset = ((S.vis_preset >= 0 && S.vis_preset < VIS_CUSTOM ? S.vis_preset : 0) + dir +
                        VIS_CUSTOM) % VIS_CUSTOM;
        S.vis_bright = k_vis[S.vis_preset].b;
        S.vis_contrast = k_vis[S.vis_preset].c;
        S.vis_colour = k_vis[S.vis_preset].s;
        S.vis_gamma = k_vis[S.vis_preset].g;
        S.vis_warmth = k_vis[S.vis_preset].w;
        break;
    case I_VIS_BRIGHT:   S.vis_bright = clampd(S.vis_bright + 0.05 * dir, 0.5, 1.6); S.vis_preset = VIS_CUSTOM; break;
    case I_VIS_CONTRAST: S.vis_contrast = clampd(S.vis_contrast + 0.05 * dir, 0.5, 1.6); S.vis_preset = VIS_CUSTOM; break;
    case I_VIS_COLOUR:   S.vis_colour = clampd(S.vis_colour + 0.05 * dir, 0.0, 2.0); S.vis_preset = VIS_CUSTOM; break;
    case I_VIS_GAMMA:    S.vis_gamma = clampd(S.vis_gamma + 0.05 * dir, 0.5, 2.0); S.vis_preset = VIS_CUSTOM; break;
    case I_VIS_WARMTH:   S.vis_warmth = clampd(S.vis_warmth + 0.05 * dir, -1.0, 1.0); S.vis_preset = VIS_CUSTOM; break;
    case I_HAZE:         S.haze = (S.haze + dir + 3) % 3; break;
    case I_HUD_DIST:   S.hud_dist = (float)clampd(S.hud_dist + 0.1 * dir, 0.5, 4.0); break;
    case I_LOOSE_2D:   S.loose_2d = !S.loose_2d; break;
    case I_GLOW_DIST:  S.glow_dist = clampd(S.glow_dist + 1.0 * dir, 1.0, 30.0); break;
    case I_SCOPE_SIZE: S.lens_scale = clampd(S.lens_scale + 0.1 * dir, 0.3, 4.0); break;
    case I_SCOPE_UP:   S.lens_up = clampd(S.lens_up + 0.005 * dir, -0.15, 0.15); break;
    case I_SCOPE_BACK: S.lens_back = clampd(S.lens_back + 0.005 * dir, -0.3, 0.3); break;
    case I_SPREAD:     S.spread = (S.spread + dir + 4) % 4; break;
    case I_GUN_AMMO:   S.gun_ammo = !S.gun_ammo; break;
    case I_HUD_LAYER:  S.hud_layer = !S.hud_layer; break;
    case I_AMMO_SIZE:  S.gun_hud_mm = clampd(S.gun_hud_mm + 0.05 * dir, 0.25, 1.0); break;
    case I_WRIST_MODE: S.wrist_mode = (S.wrist_mode + dir + 3) % 3; break;
    case I_WRIST_SIZE0: S.wrist_scale[0] = clampd(S.wrist_scale[0] + 0.1 * dir, 0.5, 2.0); break;
    case I_WRIST_SIZE1: S.wrist_scale[1] = clampd(S.wrist_scale[1] + 0.1 * dir, 0.5, 2.0); break;
    case I_WRIST_ALONG: S.wrist_along = clampd(S.wrist_along + 0.01 * dir, 0.0, 0.20); break;
    case I_WRIST_OUT:  S.wrist_out = clampd(S.wrist_out + 0.005 * dir, 0.0, 0.08); break;
    case I_WRIST_SIDE: S.wrist_side = !S.wrist_side; break;
    case I_WRIST_LOWERED: S.wrist_lowered = !S.wrist_lowered; break;
    case I_WRIST_HAND0: S.wrist_hand[0] = ((S.wrist_hand[0] % 3) + dir + 3) % 3; break;
    case I_WRIST_HAND1: S.wrist_hand[1] = ((S.wrist_hand[1] % 3) + dir + 3) % 3; break;
    case I_TWO_HAND:  S.two_hand = !S.two_hand; break;
    case I_BREATH:     S.breath_rest = k_breath_rests[(breath_index() + (dir < 0 ? 3 : 1)) % 4]; break;
    case I_LASER:      S.laser = !S.laser; break;
    case I_FLICK:      S.flick = !S.flick; break;
    case I_PUNCH:      S.punch = !S.punch; break;
    case I_GUN_MELEE:  S.gun_melee = !S.gun_melee; break;
    case I_GUN_SWAY:   S.gun_sway = !S.gun_sway; break;
    case I_ARM_SWAY:   S.arm_sway = !S.arm_sway; break;
    case I_MENU_SHAPE: S.menu_curved = !S.menu_curved; break;
    case I_MENU_DIST:  S.menu_dist = clampd(S.menu_dist + 0.05 * dir, 0.6, 1.6); break;
    case I_MENU_SIZE:  S.menu_scale = clampd(S.menu_scale + 0.05 * dir, 0.7, 1.3); break;
    case I_CROUCH:     S.crouch_head = !S.crouch_head; break;
    case I_STEPS:      S.steps = !S.steps; break;
    case I_ROOM:       S.room = !S.room; break;
    case I_SPACEWARP:  S.spacewarp = !S.spacewarp; break;
    case I_SW_MODE:    S.spacewarp = (S.spacewarp + dir + 4) % 4; break;
    case I_HAND:       S.left_handed = !S.left_handed; break;
    case I_SWAP_CROUCH: crouch_swap_set(!crouch_swapped()); break;
    case I_SCREEN_DIST: S.screen_dist = (float)clampd(S.screen_dist + 0.1 * dir, 1.0, 6.0); break;
    case I_SCREEN_SIZE: S.screen_deg = (float)clampd(S.screen_deg + 5.0 * dir, 30.0, 110.0); break;
    case I_ADVANCED:   menu_adv_set(!S.menu_adv); break;
    case I_DYNRES:     S.dynres = !S.dynres; break;
    case I_HAPTICS:
        S.haptics = (S.haptics + dir + 4) % 4;
        haptic(0, 0.6f, 0.08f, 0.0f);   /* how it feels now, on both hands */
        haptic(1, 0.6f, 0.08f, 0.0f);
        break;
    case I_CROUCH_DEPTH: S.crouch_depth = clampd(S.crouch_depth + 0.05 * dir, 0.15, 0.60); break;
    case I_VIGNETTE:   S.vignette = (S.vignette + (dir < 0 ? 2 : 1)) % 3; break;
    case I_HIDE_PIECE: S.hide_piece = (S.hide_piece + dir + 65) % 65; S.piece_said = 0; break;
    case I_EYE_RES:    S.eye_scale = clampd(S.eye_scale + 0.1 * dir, 0.6, 1.5); break;
    case I_MSAA: {
        static const int m[3] = { 1, 2, 4 };
        int at = msaa_samples(S.msaa) == 4 ? 2 : msaa_samples(S.msaa) == 2 ? 1 : 0;
        S.msaa = m[(at + dir + 3) % 3];
        break;
    }
    case I_REFRESH: {
        /* The display's own rates, in turn. */
        VrPerf p;
        int i, at = -1;
        vr_rt_perf(&p);
        if (p.nrates <= 0)
            return;
        for (i = 0; i < p.nrates; i++)
            if (fabs(p.rates[i] - S.want_refresh) < 0.5)
                at = i;
        at = at < 0 ? 0 : (at + dir + p.nrates) % p.nrates;
        S.want_refresh = p.rates[at];
        break;
    }
    case I_CPU:         S.cpu_level = (S.cpu_level + dir + 5) % 5; break;
    case I_GPU:         S.gpu_level = (S.gpu_level + dir + 5) % 5; break;
    case I_SUPERSAMPLE: S.supersample = (S.supersample + dir + 3) % 3; break;
    case I_SHARPEN:     S.sharpen = (S.sharpen + dir + 4) % 4; break;
    case I_FOVEATION:   S.foveation = (S.foveation + dir + 5) % 5; break;
    case I_ANISO: {
        int i;
        for (i = 0; i < 5 && k_aniso[i] < S.aniso; i++)
            ;
        S.aniso = k_aniso[((i < 5 ? i : 4) + dir + 5) % 5];
        break;
    }
    case I_PERF_PRESET: {
        int at = perf_at(S.perf_preset) >= 0 ? perf_at(S.perf_preset) : PERF_BUILT;
        at = (at + dir + PERF_BUILT + 1) % (PERF_BUILT + 1);
        if (at < PERF_BUILT) {
            perf_put(&k_perf[at].v);
            S.perf_preset = k_perf[at].id;
        } else
            S.perf_preset = PERF_CUSTOM;    /* the values as they are, to change by hand */
        break;
    }
    case I_PERF_SLOT:   S.perf_slot_at = (S.perf_slot_at + dir + PERF_SLOTS) % PERF_SLOTS; break;
    case I_GLOWS:       S.glows_on = !S.glows_on; break;
    case I_OWN_LIGHTS:  S.own_lights = !S.own_lights; break;
    case I_LIGHT_POOLS: S.light_pools = !S.light_pools; break;
    case I_LIGHT_SHADOWS: S.light_shadows = !S.light_shadows; break;
    case I_AO:         S.ao = (S.ao + (dir < 0 ? 2 : 1)) % 3; break;
    case I_LIGHTS_HALF: S.lights_half = !S.lights_half; break;
    case I_RENDER_THREAD: S.render_thread = !S.render_thread; break;
    case I_DEVICE_THREAD: S.device_thread = !S.device_thread; break;
    default:
        if (item >= I_INFO && item < I_INFO + Q_COUNT) {
            /* Remap: the next pad button for this control (none included). */
            int c = touch_control(item - I_INFO);
            if (c < 0)
                return;
            S.bind[c] = (S.bind[c] + dir + B_COUNT) % B_COUNT;
            S.bind_set[c] = 1;
            S.bind_menu[c] = 1;
            break;
        }
        if (item >= I_TITLE && item < I_TITLE + g_title_opts) {
            int t = item - I_TITLE;
            float v = *g_title_opt[t].value + g_title_opt[t].step * (float)dir;
            if (g_title_opt[t].kind == 3) {
                *g_title_opt[t].presses += dir;     /* a picker: the title steps it */
                fprintf(stderr, "[VR] menu: %s %+d\n", g_title_opt[t].label, dir);
                return;
            }
            if (g_title_opt[t].kind)
                return;                 /* a button or a line: nothing to change */
            if (title_opt_locked(t))
                return;                 /* out of use for now: its choice stays as it was */
            if (g_title_opt[t].names)                   /* a choice goes round */
                v = (float)((title_opt_at(t) + dir + g_title_opt[t].nnames) % g_title_opt[t].nnames);
            else if (g_title_opt[t].lo == 0.0f && g_title_opt[t].hi == 1.0f && g_title_opt[t].step == 1.0f)
                v = *g_title_opt[t].value > 0.5f ? 0.0f : 1.0f;     /* OFF / ON flips */
            *g_title_opt[t].value = v < g_title_opt[t].lo ? g_title_opt[t].lo :
                                    v > g_title_opt[t].hi ? g_title_opt[t].hi : v;
            break;
        }
        return;
    }
    /* A PERFORMANCE row changed by hand: no preset any more. */
    if ((item >= I_EYE_RES && item <= I_AO) || item == I_MSAA || item == I_SW_MODE ||
        (item >= I_TITLE && item < I_TITLE + g_title_opts && g_rate.value &&
         g_title_opt[item - I_TITLE].value == g_rate.value))
        S.perf_preset = PERF_CUSTOM;
    item_row(item, row, sizeof row);
    if (by)
        fprintf(stderr, "[VR] menu: %s (%s)\n", row, by);
    else
        fprintf(stderr, "[VR] menu: %s\n", row);
    menu_changed();
    S.gen++;                            /* the eyes' matrices may change (gun, HUD) */
}

/* -- the VR menu's pointer --
 *
 * As on the title's menus: a dot where a hand points at the panel, the
 * highlight on the row under it, the trigger that row's action. The hand
 * that points is the one whose trigger went last (the gun hand to begin
 * with). A choice's options are picked where they are; a slider is set
 * where its track is pointed at and follows the hand while the trigger is
 * held. The scroll bar (wide, and grabbable for scrolling by hand) is
 * grabbed by the trigger or the grip pulled on it -- its thumb where the
 * hand took it, its track with the thumb's middle brought to the hand --
 * and follows the hand up and down until that is let go; a grip that grabs
 * it does not turn the page.
 *
 * Either stick moves the highlight too, and has the menu once it does: the
 * dot goes and nothing under it is picked out, so a hand that only shakes
 * or drifts does not take the highlight back. The pointer returns when the
 * hand swings to point somewhere else (PTR_WAKE) or a trigger is pulled on
 * the panel, a pull that does nothing more, its dot not having been seen. */
#define PTR_WAKE   90.0f                /* design units off where it rested: about 5 degrees */
#define PTR_REST_S 0.5                  /* the resting place follows a drift, this slowly */
static struct {
    VrPose panel, aim[2];
    float  w, h, radius;                /* the panel (vr_core_menu_aim) */
    int    valid[2], have;
    int    hand;
    int    on;                          /* the hand points at the panel ... */
    float  x, y;                        /* ... here (design units, VR_MENU_W x VR_MENU_H) */
    float  hx, hy;                      /* where it was when the highlight was last its */
    int    sel;                         /* the highlight is where the pointer put it */
    int    stick;                       /* a stick has the menu, the pointer put away */
    float  rx, ry;                      /* ... and where the hand then rested */
    double rt;
    int    drag;                        /* a slider's row, held by the trigger; -1 none */
    float  t0, t1;
    int    trig_was[2];
    int    grip_was[2];
    int    sdrag;                       /* the hand holding the scroll bar; -1 none */
    int    sbar;                        /* ... which: 0 the rows', 1 the rail of pages' */
    int    sgrip;                       /* ... by its grip (0: its trigger) */
    float  soff, st0, st1;              /* the thumb's middle less the hand; its travel */
    float  sfrac;                       /* where it is held, 0..1 of the scroll */
    int    grip_took;                   /* this frame's grip pull grabbed the bar */
    int    mdrag;                       /* the hand holding the grab bar (the panel moves); -1 none */
    int    mgrip;                       /* ... by its grip (0: its trigger) */
    /* A slider's step button held by the trigger: its row and its steps (0:
     * none), how many times it has gone again, and when it next does. */
    int    rep_row, rep_arg, rep_n;
    double rep_t;
} g_mp;

/* A menu pointer's aim, steadied: on a PC headset a hand's shake, and the
 * streaming's, came through to the dot. The aim follows the hand with a
 * time constant of 0.8 ms a per cent (60: 48 ms), and fully once it is 10
 * cm or about 16 degrees behind, so a swing is not held back and a hand
 * held still is met exactly. Only the menus' pointers ask for it, on
 * copies of their own: the guns, the laser and a mounted gun use the hands
 * as they are. Off on a headset by itself. RECOMP_VR_POINTER_STEADY sets
 * it, 0 (off) to 75. */
typedef struct AimSteady {
    VrPose was[2];
    double t[2];
    int    ok[2];
} AimSteady;

static double pointer_steadiness(void)
{
    static double v = -1.0;

    if (v < 0.0) {
        const char *s = getenv("RECOMP_VR_POINTER_STEADY");
#ifdef _WIN32
        v = 60.0;
#else
        v = 0.0;
#endif
        if (s && *s)
            v = atof(s);
        v = v > 0.0 ? v < 75.0 ? v : 75.0 : 0.0;
    }
    return v;
}

static VrPose aim_steady(AimSteady *s, int h, VrPose aim, int valid)
{
    double per = pointer_steadiness(), dt = S.now - s->t[h];

    if (per <= 0.0 || !valid) {
        s->ok[h] = 0;
        return aim;
    }
    if (s->ok[h] && dt >= 0.0 && dt < 0.10) {
        VrPose was = s->was[h];
        VrV3 off = v3_sub(aim.p, was.p);
        double dot = aim.q.x * was.q.x + aim.q.y * was.q.y + aim.q.z * was.q.z + aim.q.w * was.q.w;
        double turn = (1.0 - fabs(dot)) * 100.0, far = v3_dot(off, off) / 0.01;
        double keep = exp(-dt / (0.0008 * per)) * (1.0 - clampd(turn > far ? turn : far, 0.0, 1.0));
        double w = dot < 0.0 ? -keep : keep, n;
        VrQ q;

        q.x = (1.0 - keep) * aim.q.x + w * was.q.x;
        q.y = (1.0 - keep) * aim.q.y + w * was.q.y;
        q.z = (1.0 - keep) * aim.q.z + w * was.q.z;
        q.w = (1.0 - keep) * aim.q.w + w * was.q.w;
        n = sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
        if (n > 1e-9) {
            q.x /= n; q.y /= n; q.z /= n; q.w /= n;
            aim.q = q;
            aim.p = v3_sub(aim.p, v3_scale(off, keep));
        }
    }
    s->was[h] = aim;
    s->t[h] = S.now;
    s->ok[h] = 1;
    return aim;
}

/* A change PAGE LOCK held back: felt in the hand that points, and said in
 * the log once for a row (again after two seconds), not at every step a
 * held stick or a dragged slider tries. */
static void lock_held(int item)
{
    static int last_item = -1, last_page = -1;
    static double last_t;
    char row[VR_MENU_CHARS + VR_MENU_VALUE + 4];

    haptic(g_mp.hand, 0.45f, 0.05f, 0.0f);
    if (item == last_item && S.menu_page == last_page && S.now - last_t < 2.0)
        return;
    last_item = item;
    last_page = S.menu_page;
    last_t = S.now;
    item_row(item, row, sizeof row);
    fprintf(stderr, "[VR] menu: page %s is locked: %s left as it is\n", page_name(S.menu_page), row);
}

static AimSteady g_mp_steady;

static void menu_ptr_reset(void)
{
    g_mp.have = g_mp.on = g_mp.sel = g_mp.stick = 0;
    memset(&g_mp_steady, 0, sizeof g_mp_steady);
    g_mp.drag = -1;
    g_mp.sdrag = -1;
    g_mp.mdrag = -1;
    g_mp.rep_arg = 0;
    g_mp.hand = S.left_handed ? 0 : 1;
    g_mp.trig_was[0] = g_mp.trig_was[1] = 1;    /* a trigger held as it opens is not a pull */
    g_mp.grip_was[0] = g_mp.grip_was[1] = 1;
}

/* The scroll bar's thumb to the hand's height. */
static void menu_ptr_scroll(float y)
{
    float f = g_mp.st1 > g_mp.st0 ? (y - g_mp.soff - g_mp.st0) / (g_mp.st1 - g_mp.st0) : 0.0f;
    g_mp.sfrac = f < 0.0f ? 0.0f : f > 1.0f ? 1.0f : f;
}

void vr_core_menu_aim(const VrPose *panel, float w, float h, float radius, const VrPose aim[2],
                      const int valid[2])
{
    g_mp.panel = *panel;
    g_mp.w = w;
    g_mp.h = h;
    g_mp.radius = radius;
    g_mp.aim[0] = aim_steady(&g_mp_steady, 0, aim[0], valid[0]);
    g_mp.aim[1] = aim_steady(&g_mp_steady, 1, aim[1], valid[1]);
    g_mp.valid[0] = valid[0];
    g_mp.valid[1] = valid[1];
    g_mp.have = w > 0.0f && h > 0.0f;
}

/* The title's mark (xbox_vr_menu_icon); the grab bar (vr_core_menu_moving);
 * RECENTRE's "the panel back ahead" (vr_core_menu_place_reset). */
static const unsigned char *g_menu_icon;
static int g_menu_icon_size;
static const char *g_menu_link;           /* xbox_vr_menu_link */
static int g_menu_place_reset;

void xbox_vr_menu_icon(const unsigned char *rgba, int size)
{
    g_menu_icon = size > 0 ? rgba : NULL;
    g_menu_icon_size = rgba ? size : 0;
}

void xbox_vr_menu_link(const char *text)
{
    g_menu_link = text && *text ? text : NULL;
}

static const char *update_repo(void)
{
    const char *s = g_menu_link;

    if (s && !strncmp(s, "https://", 8))
        s += 8;
    if (!s || strncmp(s, "github.com/", 11) || !strchr(s + 11, '/'))
        return NULL;
    return s + 11;
}

/* A newer release, as the app found as it started (Android: UpdateCheck.java
 * writes its version to update.txt in the files folder, the working folder;
 * the file is removed once the app is as new). Read at most once every ten
 * seconds while the menu is open. NULL with no file: nothing on the foot. */
static const char *menu_update(void)
{
    static char line[80];
    static double next = -1.0;
    static int have;

    if (S.now >= next) {
        FILE *f = fopen("update.txt", "rb");
        char v[24];
        size_t n = 0, k;

        next = S.now + 10.0;
        have = 0;
        if (f) {
            n = fread(v, 1, sizeof v - 1, f);
            fclose(f);
        }
        while (n > 0 && (v[n - 1] == '\n' || v[n - 1] == '\r' || v[n - 1] == ' '))
            n--;
        v[n] = 0;
        for (k = 0; k < n; k++)
            if (!((v[k] >= '0' && v[k] <= '9') || v[k] == '.'))
                break;
        if (n > 0 && k == n) {
            /* Pointed at and pulled it installs it (VR_HIT_UPDATE), where the
             * title names its project (update_repo); else only the news. */
            snprintf(line, sizeof line, update_repo() ? "Update available: v%s - select to install"
                     : "Update available: v%s", v);
            have = 1;
        }
    }
    return have ? line : NULL;
}

int vr_core_menu_moving(void)
{
    return S.menu_open ? g_mp.mdrag : -1;
}

int vr_core_menu_place_reset(void)
{
    int r = g_menu_place_reset;
    g_menu_place_reset = 0;
    return r;
}

void vr_core_menu_panel(float *w, float *h, float *dist, int *curved)
{
    double d = clampd(S.menu_dist, 0.6, 1.6), across = 1.555 * d * clampd(S.menu_scale, 0.7, 1.3);

    *dist = (float)d;
    *w = (float)across;
    *h = (float)(across * VR_MENU_H / VR_MENU_W);
    *curved = S.menu_curved;
}

/* Where hand h points on the panel, in design units. Flat: where its ray
 * meets the panel's plane. Curved: where it meets the cylinder from inside
 * (the hand is nearer the head than the panel), as far round as it is
 * along the panel. */
static int menu_ptr_hit(int h, float *x, float *y)
{
    VrPose inv;
    VrV3 o, d, fw;
    double t, px, py;

    if (!g_mp.have || !g_mp.valid[h])
        return 0;
    inv = pose_inv(g_mp.panel);
    fw = q_rotate(g_mp.aim[h].q, v3(0, 0, -1));
    o = pose_apply(inv, g_mp.aim[h].p);
    d = v3_sub(pose_apply(inv, v3_add(g_mp.aim[h].p, fw)), o);
    if (g_mp.radius > 0.0f) {
        double r = g_mp.radius, a = d.x * d.x + d.z * d.z, b = 2.0 * (o.x * d.x + o.z * d.z);
        double c = o.x * o.x + o.z * o.z - r * r, disc = b * b - 4.0 * a * c;
        if (a < 1e-9 || c >= 0.0 || disc < 0.0)
            return 0;
        t = (-b + sqrt(disc)) / (2.0 * a);
        if (t <= 0.0)
            return 0;
        px = atan2(o.x + t * d.x, -(o.z + t * d.z)) * r;
        py = o.y + t * d.y;
    } else {
        if (o.z <= 0.0 || d.z > -1e-6)
            return 0;
        t = -o.z / d.z;
        px = o.x + t * d.x;
        py = o.y + t * d.y;
    }
    *x = (float)((0.5 + px / g_mp.w) * VR_MENU_W);
    *y = (float)((0.5 - py / g_mp.h) * VR_MENU_H);
    return *x >= 0.0f && *x <= VR_MENU_W && *y >= 0.0f && *y <= VR_MENU_H;
}

static void menu_set_open(int open);
static void menu_change(int dir);

/* The menu's view as it is now (a choice's option, a slider's place). */
static const VrMenuView *menu_now(void)
{
    static VrMenuView v;
    vr_core_menu_view(&v);
    return &v;
}

/* A slider to `f` (0..1 of its track), a step at a time, stopping at the
 * step nearest it. */
static void menu_ptr_slide(int row, float f)
{
    /* A step's size on this row's track, once one has been taken: with the
     * hand between two steps, the nearer is the one set and no step is
     * tried. Tried and taken back every frame, the value flickered between
     * the two and each try was logged (Eye resolution 1.1x, 1.2x, 1.1x ...
     * down the log, and left where the trigger let go). */
    static int step_row = -1, step_page = -1;
    static float step;
    float at = menu_now()->frac[row];
    int k;

    if (f < 0.0f) f = 0.0f;
    if (f > 1.0f) f = 1.0f;
    if (step_row != row || step_page != S.menu_page) {
        step_row = row;
        step_page = S.menu_page;
        step = 0.0f;
    }
    for (k = 0; k < 64; k++) {
        float d = f - at, now;
        int dir = d > 0.0f ? 1 : -1;
        if (fabsf(d) < 1e-4f || (step > 0.0f && fabsf(d) <= step * 0.5f))
            break;
        menu_change(dir);
        now = menu_now()->frac[row];
        if (fabsf(now - at) > 1e-6f)
            step = fabsf(now - at);
        if (fabsf(now - at) < 1e-6f)
            break;                      /* at its end */
        if (fabsf(f - now) >= fabsf(d)) {
            menu_change(-dir);          /* past it: the step back */
            break;
        }
        at = now;
    }
}

/* A choice to its option `k`, by its own steps. */
static void menu_ptr_option(int row, int k)
{
    const VrMenuView *v = menu_now();
    int n = v->nopt[row], cur = v->cur[row], i;

    if (!lock_lets(menu_item())) {
        lock_held(menu_item());         /* (the preset below is not a menu_change) */
        return;
    }
    if (menu_item() == I_PERF_PRESET) {
        /* A preset picked outright: stepping there would apply every preset
         * passed on the way, and Custom keeps the values as they are. */
        if (k == cur)
            return;
        if (k < PERF_BUILT) {
            perf_put(&k_perf[k].v);
            S.perf_preset = k_perf[k].id;
        } else
            S.perf_preset = PERF_CUSTOM;
        fprintf(stderr, "[VR] menu: preset %s (the pointer, on its option)\n",
                k < PERF_BUILT ? k_perf[k].name : "Custom");
        menu_changed();
        S.gen++;
        return;
    }

    if (menu_item() == I_ADVANCED) {
        /* The rows above it come and go as it changes: the row index the
         * loop below watches would be another row's. */
        if (k != cur) {
            g_change_by = "the pointer, on its option";
            menu_change(1);
        }
        return;
    }
    for (i = 0; i <= n && cur != k; i++) {
        g_change_by = "the pointer, on its option";
        menu_change(k > cur ? 1 : -1);
        if (menu_now()->cur[row] == cur)
            break;
        cur = menu_now()->cur[row];
    }
}

/* A slider's step button: `steps` of its row's steps (below zero: down). A
 * title's number takes them as one change, stopping at its end; 0 back
 * when it was there already (nothing changed, nothing logged). */
static int menu_ptr_step(int row, int steps)
{
    int item, k;

    S.menu_sel = row;
    item = menu_item();
    if (!lock_lets(item)) {
        lock_held(item);
        return 0;
    }
    if (item >= I_TITLE && item < I_TITLE + g_title_opts && g_title_opt[item - I_TITLE].stepper) {
        int t = item - I_TITLE;
        float to = *g_title_opt[t].value + g_title_opt[t].step * (float)steps;
        to = to < g_title_opt[t].lo ? g_title_opt[t].lo : to > g_title_opt[t].hi ? g_title_opt[t].hi : to;
        if (to == *g_title_opt[t].value || title_opt_locked(t))
            return 0;
        menu_change(steps);
        return 1;
    }
    for (k = 0; k < abs(steps); k++)
        menu_change(steps > 0 ? 1 : -1);
    return 1;
}

/* A step button held goes on stepping: after STEP_WAIT_S, every STEP_SLOW_S
 * for the first STEP_SLOW_N, then every STEP_FAST_S (14 a second). Slow
 * enough at first to stop on a number; the bar is there for the long way. */
#define STEP_WAIT_S 0.40
#define STEP_SLOW_S 0.14
#define STEP_SLOW_N 6
#define STEP_FAST_S 0.07

/* Once a frame while the menu is open, the triggers' pulls into edge[]:
 * 0 when the pointer did nothing with them, 1 when it acted, 2 when the
 * pull is the highlighted row's own action (as A). */
/* The WHAT'S NEW window: opened by the foot's "Update available" or the
 * ABOUT page's UPDATE TO LATEST, it asks the updater to check (nothing is
 * downloaded) and shows what changed in every release since this build,
 * scrolled by the stick or its arrows. INSTALL (or A) downloads and
 * installs the release, the ABOUT page's UPDATE TO LATEST row then saying
 * how it goes; NOT NOW (or B) closes it. Read from the updater four times
 * a second while it is open. */
static struct {
    int    open, scroll;
    double polled;
    char   ver[24];
    char   notes[16384];
} g_news;

static void news_poll(void)
{
    if (g_news.polled >= 0.0 && S.now - g_news.polled < 0.25)
        return;
    g_news.polled = S.now;
    vr_rt_update(NULL, 0, g_update_said, sizeof g_update_said);
    g_update_at = S.now;
    vr_rt_update_notes(g_news.ver, sizeof g_news.ver, g_news.notes, sizeof g_news.notes);
}

static void news_open(void)
{
    if (!update_repo())
        return;
    g_news.open = 1;
    g_news.scroll = 0;
    g_news.polled = -1.0;
    news_poll();
    if (!g_news.notes[0])
        vr_rt_update(update_repo(), 1, g_update_said, sizeof g_update_said);
    fprintf(stderr, "[VR] menu: what's new%s\n", g_news.notes[0] ? " (as the last check found)" : ", checking");
}

static void news_install(void)
{
    int it[VR_MENU_ROWS], n, k;

    if (!g_news.notes[0] || !update_repo())
        return;
    g_news.open = 0;
    S.menu_page = P_ABOUT;
    n = page_items(S.menu_page, it, NULL);
    for (k = 0, S.menu_sel = 0; k < n; k++)
        if (it[k] == I_UPDATE)
            S.menu_sel = k;
    g_mp.sel = 1;
    vr_rt_update(update_repo(), 2, g_update_said, sizeof g_update_said);
    g_update_at = S.now;
    fprintf(stderr, "[VR] menu: install v%s\n", g_news.ver);
}

static int menu_ptr_update(const VrControls *c, int *edge, double now_s)
{
    int it[VR_MENU_ROWS], n = page_items(S.menu_page, it, NULL), h, page_row = -1, k;
    float x[2] = { 0, 0 }, y[2] = { 0, 0 };
    int sees[2], gedge[2];
    VrMenuHit hit;

    for (k = 0; k < n; k++)
        if (it[k] == I_PAGE)
            page_row = k;
    g_mp.grip_took = 0;
    for (h = 0; h < 2; h++) {
        int t = c->trigger[h] > 0.6f, g = c->squeeze[h] > 0.6f;
        edge[h] = t && !g_mp.trig_was[h];
        g_mp.trig_was[h] = t;
        gedge[h] = g && !g_mp.grip_was[h];
        g_mp.grip_was[h] = g;
        sees[h] = menu_ptr_hit(h, &x[h], &y[h]);
        if (edge[h] && sees[h])
            g_mp.hand = h;
    }
    if (g_mp.sdrag >= 0) {
        /* The scroll bar held: it follows the hand, on the panel or off it,
         * until what took it is let go. */
        h = g_mp.sdrag;
        if (g_mp.sgrip ? c->squeeze[h] > 0.6f : c->trigger[h] > 0.6f) {
            g_mp.hand = h;
            g_mp.on = sees[h];
            if (sees[h]) {
                g_mp.x = x[h];
                g_mp.y = y[h];
                menu_ptr_scroll(y[h]);
            }
            g_mp.hx = g_mp.x;
            g_mp.hy = g_mp.y;
            return edge[h] ? 1 : 0;
        }
        g_mp.sdrag = -1;
    }
    if (g_mp.mdrag >= 0) {
        /* The grab bar held: the runtime moves the panel with the hand
         * until what took it is let go. */
        h = g_mp.mdrag;
        if (g_mp.mgrip ? c->squeeze[h] > 0.6f : c->trigger[h] > 0.6f) {
            g_mp.hand = h;
            g_mp.on = sees[h];
            if (sees[h]) {
                g_mp.x = g_mp.hx = x[h];
                g_mp.y = g_mp.hy = y[h];
            }
            return edge[h] ? 1 : 0;
        }
        g_mp.mdrag = -1;
        haptic(h, 0.20f, 0.015f, 0.0f);
        fprintf(stderr, "[VR] menu: moved\n");
    }
    if (!sees[g_mp.hand] && sees[g_mp.hand ^ 1] && g_mp.drag < 0)
        g_mp.hand ^= 1;
    h = g_mp.hand;
    g_mp.on = sees[h];
    if (!g_mp.on) {
        if (g_mp.drag >= 0 && !(c->trigger[h] > 0.6f))
            g_mp.drag = -1;
        if (!(c->trigger[h] > 0.6f))
            g_mp.rep_arg = 0;
        return 0;
    }
    g_mp.x = x[h];
    g_mp.y = y[h];

    if (g_mp.drag >= 0) {
        /* A slider held: it follows the hand along its track. */
        if (c->trigger[h] > 0.6f && g_mp.drag < n) {
            S.menu_sel = g_mp.drag;
            if (g_mp.t1 > g_mp.t0)
                menu_ptr_slide(g_mp.drag, (g_mp.x - g_mp.t0) / (g_mp.t1 - g_mp.t0));
            return edge[h] ? 1 : 0;
        }
        g_mp.drag = -1;
    }

    if (g_mp.stick) {
        /* A stick has the menu: is the hand pointing again? */
        float dx = g_mp.x - g_mp.rx, dy = g_mp.y - g_mp.ry;
        double k_rest = clampd((now_s - g_mp.rt) / PTR_REST_S, 0.0, 1.0);

        g_mp.rt = now_s;
        g_mp.rep_arg = 0;
        if (edge[h]) {
            g_mp.stick = 0;
            g_mp.hx = g_mp.x;
            g_mp.hy = g_mp.y;
            haptic(h, 0.10f, 0.010f, 0.0f);
            return 1;
        }
        if (dx * dx + dy * dy <= PTR_WAKE * PTR_WAKE) {
            g_mp.rx += dx * (float)k_rest;
            g_mp.ry += dy * (float)k_rest;
            g_mp.on = 0;
            return 0;
        }
        g_mp.stick = 0;
    }

    vr_draw_menu_hit(g_mp.x, g_mp.y, &hit);
    if (hit.kind == VR_HIT_MOVE && (edge[h] || gedge[h])) {
        /* The grab bar taken: by the trigger or the grip, held to move. */
        g_mp.mdrag = h;
        g_mp.mgrip = !edge[h];
        g_mp.grip_took = gedge[h];
        haptic(h, 0.30f, 0.02f, 0.0f);
        return 1;
    }
    if ((hit.kind == VR_HIT_SCROLL || hit.kind == VR_HIT_THUMB || hit.kind == VR_HIT_TAB_SCROLL ||
         hit.kind == VR_HIT_TAB_THUMB) && (edge[h] || gedge[h])) {
        /* A scroll bar taken: the rows' or the rail's. */
        g_mp.sdrag = h;
        g_mp.sbar = hit.kind == VR_HIT_TAB_SCROLL || hit.kind == VR_HIT_TAB_THUMB;
        g_mp.sgrip = !edge[h];
        g_mp.grip_took = gedge[h];
        g_mp.st0 = hit.t0;
        g_mp.st1 = hit.t1;
        g_mp.soff = hit.kind == VR_HIT_THUMB || hit.kind == VR_HIT_TAB_THUMB ? g_mp.y - hit.mid : 0.0f;
        menu_ptr_scroll(g_mp.y);
        haptic(h, 0.25f, 0.015f, 0.0f);
        return 1;
    }
    {
        /* The highlight to the row under the dot, once the hand has moved. */
        int r = hit.kind == VR_HIT_TAB ? page_row : hit.kind ? hit.row : -1;
        if (r >= 0 && r < n && item_picks(it[r]) && r != S.menu_sel) {
            float dx = g_mp.x - g_mp.hx, dy = g_mp.y - g_mp.hy;
            if (dx * dx + dy * dy > 36.0f) {
                S.menu_sel = r;
                g_mp.sel = 1;
                haptic(h, 0.10f, 0.010f, 0.0f);
            }
        }
        if (r == S.menu_sel) {
            g_mp.hx = g_mp.x;
            g_mp.hy = g_mp.y;
        }
    }
    if (g_mp.rep_arg) {
        /* A step button held: it goes on while the trigger is down and the
         * dot is still on it (off it, it waits; let go, it is over). */
        if (!(c->trigger[h] > 0.6f))
            g_mp.rep_arg = 0;
        else if (!edge[h] && hit.kind == VR_HIT_STEP && hit.row == g_mp.rep_row &&
                 hit.arg == g_mp.rep_arg && now_s >= g_mp.rep_t) {
            if (menu_ptr_step(hit.row, hit.arg))
                haptic(h, 0.10f, 0.010f, 0.0f);
            g_mp.rep_t = now_s + (++g_mp.rep_n > STEP_SLOW_N ? STEP_FAST_S : STEP_SLOW_S);
            return 1;
        }
    }
    if (!edge[h])
        return 0;
    switch (hit.kind) {
    case VR_HIT_UPDATE:
        /* The foot's notice: what is new, before anything is downloaded. */
        news_open();
        break;
    case VR_HIT_NEWS:
        if (hit.arg == 0)
            news_install();
        else if (hit.arg == 1)
            g_news.open = 0;
        else if (hit.arg == 2 || hit.arg == 3)
            g_news.scroll += hit.arg == 2 ? -6 : 6;
        if (hit.arg <= 3)
            haptic(h, 0.20f, 0.015f, 0.0f);
        break;
    case VR_HIT_TAB:
        if (hit.arg >= 0 && hit.arg < g_ntab && g_tab_page[hit.arg] != S.menu_page) {
            S.menu_page = g_tab_page[hit.arg];
            fprintf(stderr, "[VR] menu: page %s\n", page_name(S.menu_page));
            n = page_items(S.menu_page, it, NULL);
            for (k = 0, S.menu_sel = 0; k < n; k++)
                if (it[k] == I_PAGE)
                    S.menu_sel = k;
            g_mp.sel = 1;
        }
        break;
    case VR_HIT_OPT:
        S.menu_sel = hit.row;
        menu_ptr_option(hit.row, hit.arg);
        break;
    case VR_HIT_LEFT:
    case VR_HIT_RIGHT:
        S.menu_sel = hit.row;
        g_change_by = n > 0 && hit.row >= 0 && hit.row < n && menu_now()->ctl[hit.row] == VR_CTL_TOGGLE
                      ? "the pointer, on its switch" : "the pointer, on an arrow";
        menu_change(hit.kind == VR_HIT_LEFT ? -1 : 1);
        break;
    case VR_HIT_STEP:
        if (!menu_ptr_step(hit.row, hit.arg) && page_locked())
            break;                      /* held by PAGE LOCK: no stepping on while held down */
        g_mp.rep_row = hit.row;
        g_mp.rep_arg = hit.arg;
        g_mp.rep_n = 0;
        g_mp.rep_t = now_s + STEP_WAIT_S;
        break;
    case VR_HIT_SLIDER:
        S.menu_sel = hit.row;
        if (hit.row >= 0 && hit.row < n && !lock_lets(it[hit.row])) {
            lock_held(it[hit.row]);     /* PAGE LOCK: not taken to follow the hand */
            break;
        }
        g_mp.drag = hit.row;
        g_mp.t0 = hit.t0;
        g_mp.t1 = hit.t1;
        if (hit.t1 > hit.t0)
            menu_ptr_slide(hit.row, (g_mp.x - hit.t0) / (hit.t1 - hit.t0));
        break;
    case VR_HIT_ROW:
        if (hit.row >= 0 && hit.row < n && item_picks(it[hit.row])) {
            S.menu_sel = hit.row;
            haptic(h, 0.25f, 0.015f, 0.0f);
            return 2;                   /* the row's own action, as A */
        }
        break;
    default:
        break;                          /* the panel itself: nothing */
    }
    haptic(h, 0.25f, 0.015f, 0.0f);
    return 1;
}

static double g_menu_opened_at = -1.0;   /* S.now as the menu last opened */

static void menu_set_open(int open)
{
    if (S.menu_open == open)
        return;
    S.menu_open = open;
    if (open)
        g_menu_opened_at = S.now;
    g_news.open = 0;                    /* WHAT'S NEW goes with the menu */
    /* In a network game the title is not held under the menu: decided here,
     * for as long as it stays open. RECOMP_VR_MENU_LIVE=1 for every game
     * (to try it with nobody to play against), =0 for none. */
    {
        const char *v = getenv("RECOMP_VR_MENU_LIVE");
        S.menu_live = open && (v && *v ? atoi(v) != 0 : (g_net_live && g_net_live()));
    }
    /* The title checks the current frame. S.title_menu can linger for
     * three frames after TS2's own pause screen for controller debouncing. */
    S.menu_redraw = open && !S.menu_live && S.menu_redraw_ready &&
                    S.mode == XBOX_VR_MODE_STEREO && xbox_vr_single_pass();
    if (open) {
        /* RESUME, at the foot of the rail: the trigger closes it again. */
        int it[VR_MENU_ROWS];
        S.menu_sel = page_items(S.menu_page, it, NULL) - 1;
    }
    S.menu_dy = S.menu_dx = 0;
    S.test_on = 0;
    g_sv.fresh = 0;                     /* the saves may have changed in play */
    g_sv.armed = 0;
    menu_ptr_reset();
    if (!open && S.menu_dirty) {
        menu_store_save("the VR menu closed");
    }
    if (!open && g_net_closed)
        g_net_closed();                 /* the NETWORK page's rows, as they were left */
    if (open && S.open)
        wheel_close(0);
    S.fire_lock = 1;                    /* no shot from the trigger that closed it */
    fprintf(stderr, "[VR] menu %s\n", !open ? "closed" : S.menu_live
            ? "open over the running game (a network game: the title is not held)"
            : S.menu_redraw ? "open: frozen world with head tracking" : "open: the game is paused");
}

/* A stick held one way: once at once, then again every 0.18 s after 0.4 s. */
static int menu_repeat(double v, int *dir, double *t, double now_s)
{
    int d = v > 0.6 ? 1 : v < -0.6 ? -1 : 0;

    if (!d) {
        *dir = 0;
        return 0;
    }
    if (d != *dir) {
        *dir = d;
        *t = now_s + 0.4;
        return d;
    }
    if (now_s >= *t) {
        *t = now_s + 0.18;
        return d;
    }
    return 0;
}

/* The button test: name each control as it goes down; one held for
 * TEST_HOLD_S leaves it. */
static void test_input(const VrControls *c, double now_s)
{
    int q;

    for (q = 0; q < Q_COUNT; q++) {
        if (touch_down(c, q) && !touch_down(&S.prev, q)) {
            int b = touch_bound(q);
            char id[24];
            pad_id(b, id, sizeof id);
            S.test_last = q;
            S.test_hold = q;
            S.test_t0 = now_s;
            fprintf(stderr, "[VR] button test: %s (/user/hand/%s) presses %s (%s): %s\n",
                    k_touch[q].name, k_touch[q].path, k_pad_names[b], id, pad_action(b));
        }
    }
    if (S.test_hold >= 0 && !touch_down(c, S.test_hold))
        S.test_hold = -1;
    if (S.test_hold >= 0 && now_s - S.test_t0 >= TEST_HOLD_S) {
        S.test_on = 0;
        S.test_hold = -1;
        S.menu_dy = S.menu_dx = 0;
        fprintf(stderr, "[VR] button test: left\n");
    }
}

/* A stick's push to the side that changes a value: well over (0.85), more
 * sideways than up or down by two to one, and neither stick pressed in --
 * not the thumb resting on it, a push up or down that drifts, or the two
 * sticks clicked to open the menu, so a value is not changed by accident
 * (it was 0.6, either way). Once it has changed one, held past 0.6 it
 * repeats as before. */
static double menu_stick_x(const VrControls *c)
{
    int s = fabs(c->stick_x[0]) > fabs(c->stick_x[1]) ? 0 : 1;
    double x = c->stick_x[s], y = c->stick_y[s];

    if (c->stick_click[0] || c->stick_click[1])
        return 0.0;
    if (S.menu_dx)
        return x;                       /* held: menu_repeat's own 0.6 */
    return fabs(x) >= 0.85 && fabs(x) >= 2.0 * fabs(y) ? x : 0.0;
}

static void menu_input(const VrControls *c, double now_s)
{
    double y = fabs(c->stick_y[0]) > fabs(c->stick_y[1]) ? c->stick_y[0] : c->stick_y[1];
    double x = menu_stick_x(c);
    int dy = menu_repeat(y, &S.menu_dy, &S.menu_ty, now_s);
    int dx = menu_repeat(x, &S.menu_dx, &S.menu_tx, now_s);
    int edge[2], ptr = menu_ptr_update(c, edge, now_s);
    /* A trigger the pointer took is its; one pulled pointing away from the
     * panel closes the menu from RESUME (where it opens), and nothing else:
     * it picked whatever row was highlighted, as A does, and a trigger
     * pulled while looking elsewhere changed it. */
    int by_a = c->a && !S.prev.a, by_row = ptr == 2, by_away = !ptr && (edge[0] || edge[1]);
    int act = by_a || by_row || by_away;
    int it[VR_MENU_ROWS], n = page_items(S.menu_page, it, NULL), item, k;
    /* Half a second from opening, nothing is changed: the sticks clicked
     * to open it and the hands settling (GAME SOUNDS went off four lines
     * after the menu opened). */
    int settling = g_menu_opened_at >= 0.0 && S.now - g_menu_opened_at < 0.5;

    if (g_news.open) {
        /* The WHAT'S NEW window has the controls: the stick scrolls, A
         * installs, B closes it (the menu stays). */
        if (dy)
            g_news.scroll -= 3 * dy;
        if (g_news.scroll < 0)
            g_news.scroll = 0;
        if (c->b && !S.prev.b)
            g_news.open = 0;
        else if (c->a && !S.prev.a && !settling)
            news_install();
        return;
    }
    if (!g_mp.grip_took && g_mp.sdrag < 0 && g_mp.mdrag < 0) {
        /* The grips turn the page, unless one took the scroll bar. */
        if (c->squeeze[0] > 0.6f && S.prev.squeeze[0] <= 0.6f) { menu_page(-1); S.menu_sel = 0; return; }
        if (c->squeeze[1] > 0.6f && S.prev.squeeze[1] <= 0.6f) { menu_page(+1); S.menu_sel = 0; return; }
    }
    if (dy || dx) {
        /* The stick has the menu, until the hand points again
         * (menu_ptr_update). */
        g_mp.sel = 0;
        g_mp.stick = 1;
        g_mp.on = 0;
        g_mp.rx = g_mp.x;
        g_mp.ry = g_mp.y;
        g_mp.rt = now_s;
        g_mp.hx = g_mp.x;
        g_mp.hy = g_mp.y;
    }
    if (dy) {
        /* The next row that can be picked; up is +y. */
        for (k = 0; k < n; k++) {
            S.menu_sel = (S.menu_sel - dy + n) % n;
            if (item_picks(it[S.menu_sel]))
                break;
        }
    }
    if (dx && !settling) {
        g_change_by = "a stick";
        menu_change(dx);
    }
    if (c->b && !S.prev.b) {
        menu_set_open(0);
        return;
    }
    if (!act || settling)
        return;
    item = menu_item();
    if (by_away && !by_a && !by_row && item != I_RESUME)
        return;                         /* pointing away: only RESUME */
    if (!lock_lets(item)) {
        lock_held(item);                /* PAGE LOCK: nothing on this page acts */
        return;
    }
    if (item == I_PAGE_LOCK) {
        page_lock_toggle();
        return;
    }
    if (item == I_PAGE_DEFAULTS) {
        page_defaults();
        return;
    }
    if (item >= I_TITLE && item < I_TITLE + g_title_opts && g_title_opt[item - I_TITLE].kind == 1) {
        /* The title's button: counted, for the title to act on. */
        (*g_title_opt[item - I_TITLE].presses)++;
        fprintf(stderr, "[VR] menu: %s pressed\n", g_title_opt[item - I_TITLE].label);
    } else if (item == I_RESUME)
        menu_set_open(0);
    else if (item == I_RECENTRE) {
        vr_core_recenter();
        g_menu_place_reset = 1;         /* the panel back ahead too, if it was moved */
        fprintf(stderr, "[VR] menu: recentred\n");
    } else if (item == I_SHOT) {
        g_menu_shot = 1;
    } else if (item == I_QUIT) {
        /* Asked twice, since a level's progress since its last save goes
         * as when the console is switched off (vr_core_menu_quit). */
        if (g_quit_armed_at > 0.0 && S.now - g_quit_armed_at < 4.0) {
            /* What was changed in the menu this time is kept first, as
             * closing it keeps it (menu_set_open). */
            if (S.menu_dirty) {
                menu_store_save("the VR menu's quit game");
            }
            g_menu_quit = 1;
            fprintf(stderr, "[VR] menu: quit game\n");
        } else {
            g_quit_armed_at = S.now;
        }
    } else if (item == I_RESET_BINDS) {
        binds_reset();
    } else if (item >= I_SEC_MORE && item <= I_SEC_MORE_END) {
        sec_more_toggle(item - I_SEC_MORE);
    } else if (item == I_COLLECT_LOGS) {
        char dir[160];
        int n = vr_saves_collect_logs(dir, sizeof dir);
        if (n > 0)
            snprintf(g_collect_said, sizeof g_collect_said, "%d files: %s", n, dir);
        else
            snprintf(g_collect_said, sizeof g_collect_said, "Failed");
        g_collect_at = S.now;
    } else if (item == I_UPDATE) {
        news_open();
        g_update_at = S.now;
    } else if (item == I_ADV_MORE) {
        menu_adv_set(!S.menu_adv);
    } else if (item == I_SAVE_DELETE || item == I_TRASH_RESTORE || item == I_BACKUP_NOW ||
               item == I_BACKUP_RESTORE) {
        saves_press(item);
    } else if (item == I_PERF_LOAD) {
        int k = S.perf_slot_at;
        if (S.perf_slot_set[k]) {
            perf_put(&S.perf_slot[k]);
            S.perf_preset = PERF_SLOT0 + k;
            menu_changed();
            fprintf(stderr, "[VR] menu: performance slot %d loaded\n", k + 1);
        }
    } else if (item == I_PERF_SAVE) {
        int k = S.perf_slot_at;
        perf_get(&S.perf_slot[k]);
        S.perf_slot_set[k] = 1;
        S.perf_preset = PERF_SLOT0 + k;
        menu_changed();
        if (menu_store_save("save graphics preset")) {
            saves_say(item, "Saved");
            fprintf(stderr, "[VR] menu: performance settings saved to slot %d\n", k + 1);
        } else {
            saves_say(item, "Save failed");
        }
    } else if (item == I_PERF_MEASURE) {
        /* Starts when the menu closes, in play. */
        S.meas.on = !S.meas.on;
        S.meas.step = -1;
        fprintf(stderr, "[VR] measure settings: %s\n", S.meas.on ? "when the menu closes" : "off");
    } else if (item == I_BUTTON_TEST) {
        S.test_on = 1;
        S.test_last = S.test_hold = -1;
        fprintf(stderr, "[VR] button test: on\n");
    } else if (item == I_PAGE) {
        menu_page(+1);
    } else {
        /* A value. The pointer on the row's name picks it out and no more
         * where the row has a control of its own to point at (its options,
         * arrows, slider or switch); only a row of text alone changes on
         * its name, as it did. */
        if (by_row && !by_a && S.menu_sel >= 0 && S.menu_sel < n &&
            menu_now()->ctl[S.menu_sel] != VR_CTL_TEXT)
            return;
        g_change_by = by_a ? "A" : "the pointer, on its row";
        menu_change(1);
    }
}

int vr_core_menu_open(void) { return S.menu_open; }

/* The menu's choices kept now, if any changed since they were last kept.
 * Called as the app loses the headset's focus (vr_openxr.c), the first
 * thing that happens when it is closed from the headset's own menu. They
 * were kept only as the menu closed or by its QUIT GAME, so a change made
 * and the app then closed with the menu still open was lost: Anti-aliasing
 * set to Off and Foveation to Low, the app closed, and the next start was
 * at 2x with no foveation again (the headset's log). */
void vr_core_menu_keep(void)
{
    if (S.menu_dirty) {
        menu_store_save("the app lost the headset's focus");
    }
}

/* SPACEWARP (the GRAPHICS page): its mode now (0 off, 1 on, 2 motion,
 * 3 motion with the vectors' y the other way). */
int vr_core_spacewarp(void)
{
    return S.spacewarp;
}

typedef struct { int set; float pos[3], right[3], up[3], fwd[3]; } VrTitleCamArgs;

static void set_title_camera_run(const void *p)
{
    const VrTitleCamArgs *a = (const VrTitleCamArgs *)p;
    int k;

    if (!a->set) {
        S.tcam_set = 0;
        return;
    }
    for (k = 0; k < 3; k++) {
        S.tcam_pos[k] = a->pos[k];
        S.tcam_rot[k * 3 + 0] = a->right[k];
        S.tcam_rot[k * 3 + 1] = a->up[k];
        S.tcam_rot[k * 3 + 2] = a->fwd[k];
    }
    S.tcam_set = 1;
}

void xbox_vr_set_title_camera(const float pos[3], const float right[3], const float up[3], const float fwd[3])
{
    VrTitleCamArgs a;

    memset(&a, 0, sizeof a);
    if (pos && right && up && fwd) {
        a.set = 1;
        memcpy(a.pos, pos, sizeof a.pos);
        memcpy(a.right, right, sizeof a.right);
        memcpy(a.up, up, sizeof a.up);
        memcpy(a.fwd, fwd, sizeof a.fwd);
    }
    VR_DEVICE_RUN(set_title_camera_run, a);
}

/* What SpaceWarp's vectors need of the frame being shown: the camera its
 * eyes were drawn about (tracking space) and the title's camera then. */
void vr_core_sw_camera(VrSwCam *out)
{
    memset(out, 0, sizeof *out);
    out->cam = S.cam;
    out->upm = S.upm > 0.0 ? S.upm : 1.0;
    out->have_title = S.tcam_set;
    memcpy(out->tpos, S.tcam_pos, sizeof out->tpos);
    memcpy(out->trot, S.tcam_rot, sizeof out->trot);
}

/* DYNAMIC RESOLUTION (the GRAPHICS page): on now. */
int vr_core_dynres(void)
{
    return S.dynres;
}

/* MEASURE SETTINGS stepping through its settings now (the menu closed). */
int vr_core_measuring(void)
{
    return S.meas.on && S.meas.step >= 0;
}

/* QUIT GAME (the GENERAL page, pressed twice): the app is to end (vr_openxr.c
 * asks the runtime to end the session, as the Quest's own menu would). */
int vr_core_menu_quit(void)
{
    return g_menu_quit;
}

/* The menu's "save screenshot", once: the number to save it as, or -1. */
int vr_core_menu_take_shot(void)
{
    if (!g_menu_shot)
        return -1;
    g_menu_shot = 0;
    return g_menu_shots++;
}

/* How many screenshots the VR menu has saved this run: a title can log what
 * it knows of the moment one was taken. */
unsigned xbox_vr_shots_taken(void)
{
    return (unsigned)g_menu_shots;
}

#define ROW(kd, col, lab, ...) do { \
        snprintf(out->label[out->n], sizeof out->label[0], "%s", lab); \
        snprintf(out->value[out->n], sizeof out->value[0], __VA_ARGS__); \
        out->kind[out->n] = kd; out->rgb[out->n] = col; out->n++; } while (0)

static void test_view(VrMenuView *out)
{
    const VrControls *c = &S.c;
    int q;

    snprintf(out->title, sizeof out->title, "Button test");
    snprintf(out->subtitle, sizeof out->subtitle, "Hold any control to leave");
    out->sel = -1;
    out->n = 0;
    ROW(VR_ROW_INFO, 0x9AA0A8, "Press any Touch control", "%s", "");
    out->n++;
    if (S.test_last >= 0) {
        int b = touch_bound(S.test_last);
        char id[24];
        pad_id(b, id, sizeof id);
        ROW(VR_ROW_FIXED, 0x4CC3FF, "Touch", "%s", k_touch[S.test_last].name);
        ROW(VR_ROW_INFO, 0x9AA0A8, k_touch[S.test_last].path, "%s", "");
        ROW(VR_ROW_FIXED, 0, "Xbox pad", "%s", k_pad_names[b]);
        ROW(VR_ROW_FIXED, 0, "Id", "%s", id);
        ROW(VR_ROW_FIXED, 0, "In the game", "%s", pad_action(b));
    } else {
        out->n += 5;
    }
    out->n++;
    ROW(VR_ROW_FIXED, 0, "Triggers", "L %.2f  R %.2f", (double)c->trigger[0], (double)c->trigger[1]);
    ROW(VR_ROW_FIXED, 0, "Grips", "L %.2f  R %.2f", (double)c->squeeze[0], (double)c->squeeze[1]);
    ROW(VR_ROW_FIXED, 0, "Left stick", "%+.2f %+.2f", (double)c->stick_x[0], (double)c->stick_y[0]);
    ROW(VR_ROW_FIXED, 0, "Right stick", "%+.2f %+.2f", (double)c->stick_x[1], (double)c->stick_y[1]);
    {
        char held[VR_MENU_CHARS + 1] = "Held";
        size_t len = 4;
        for (q = 0; q < Q_COUNT; q++)
            if (touch_down(c, q) && len + 1 + strlen(k_touch[q].name) < sizeof held) {
                len += (size_t)snprintf(held + len, sizeof held - len, " %s", k_touch[q].name);
            }
        ROW(VR_ROW_INFO, 0x9AA0A8, held, "%s", "");
    }
    snprintf(out->help[0], sizeof out->help[0], "Hold any control|to leave");
    out->help[1][0] = 0;
    out->hold = S.test_hold >= 0 ? (float)clampd((S.now - S.test_t0) / TEST_HOLD_S, 0.0, 1.0) : 0.0f;
}

void vr_core_menu_view(VrMenuView *out)
{
    int it[VR_MENU_ROWS], n, i;
    const char *sec[VR_MENU_ROWS];

    memset(out, 0, sizeof *out);
    out->scroll_set = out->tab_scroll_set = -1.0f;
    out->open = S.menu_open;
    out->live = S.menu_open && S.menu_live;
    build_line(out->build, sizeof out->build);
    snprintf(out->brand, sizeof out->brand, "%s", recomp_build_name()[0] ? recomp_build_name() : "VR menu");
    for (i = 0; i < 3; i++)
        snprintf(out->group_name[i], sizeof out->group_name[0], "%s", k_group_names[i]);
    if (S.test_on) {
        test_view(out);
        return;
    }
    snprintf(out->title, sizeof out->title, "%s", page_name(S.menu_page));
    out->subtitle[0] = 0;               /* the page's name alone: no line on what it holds under it */
    {
        int p;
        for (p = 0, i = 0; p < P_COUNT && i < VR_MENU_TABS; p++) {
            if (!page_shown(p))
                continue;
            if (p == S.menu_page)
                out->tab = i;
            g_tab_page[i] = p;
            out->tab_group[i] = (signed char)page_group(p);
            snprintf(out->tabs[i++], sizeof out->tabs[0], "%s", page_name(p));
        }
        out->ntabs = g_ntab = i;
    }
    if (S.menu_page == P_SAVES)
        saves_fresh();
    n = page_items(S.menu_page, it, sec);
    for (i = 0; i < n && i < VR_MENU_ROWS; i++) {
        item_text(it[i], out->label[i], sizeof out->label[0], out->value[i], sizeof out->value[0]);
        snprintf(out->note[i], sizeof out->note[0], "%s", g_note);
        if (sec[i])
            snprintf(out->section[i], sizeof out->section[0], "%s", sec[i][0] ? sec[i] : " ");
        out->kind[i] = it[i] == I_PAGE ? VR_ROW_TABS : item_picks(it[i]) ? VR_ROW_ITEM
                     : it[i] >= I_INFO ? VR_ROW_FIXED : VR_ROW_INFO;
        out->place[i] = it[i] == I_RECENTRE || it[i] == I_QUIT || it[i] == I_RESUME ? VR_PLACE_TOP
                      : it[i] == I_PAGE_LOCK || it[i] == I_PAGE_DEFAULTS ? VR_PLACE_ACTIONS
                      : it[i] >= I_SEC_MORE && it[i] <= I_SEC_MORE_END ? VR_PLACE_MORE : VR_PLACE_SECTION;
        if (out->kind[i] == VR_ROW_FIXED)
            out->rgb[i] = 0x9AA0A8;
        item_ctl(it[i], out, i);
    }
    out->n = i;
    out->sel = S.menu_sel < n ? S.menu_sel : 0;
    menu_about(it[out->sel], S.menu_page, out);
    {
        int k = title_page_of(S.menu_page);
        if (k >= 0 && g_canvas[k].set) {
            out->has_canvas = 1;
            out->shapes = g_canvas[k].shapes;
            out->nshapes = g_canvas[k].count && g_canvas[k].shapes ? *g_canvas[k].count : 0;
            snprintf(out->canvas_head, sizeof out->canvas_head, "%s", g_canvas[k].head ? g_canvas[k].head : "");
            snprintf(out->canvas_caption, sizeof out->canvas_caption, "%s",
                     g_canvas[k].caption ? g_canvas[k].caption : "");
        }
    }
    out->step_row = g_mp.rep_row;
    out->step_arg = S.menu_open ? g_mp.rep_arg : 0;
    out->ptr_on = S.menu_open && g_mp.on;
    out->ptr_sel = g_mp.sel;
    out->ptr_x = g_mp.x;
    out->ptr_y = g_mp.y;
    out->handle = 0;
    if (S.menu_open && g_mp.mdrag >= 0) {
        out->handle = 2;
    } else if (S.menu_open && g_mp.on) {
        VrMenuHit at;
        if (vr_draw_menu_hit(g_mp.x, g_mp.y, &at) && at.kind == VR_HIT_MOVE)
            out->handle = 1;
    }
    out->icon = g_menu_icon;
    out->icon_size = g_menu_icon_size;
    out->link = g_menu_link;
    out->update = S.menu_open ? menu_update() : NULL;
    if (S.menu_open && g_news.open) {
        int most;
        news_poll();
        out->news_open = 1;
        out->news_ready = g_news.notes[0] != 0;
        out->news_text = g_news.notes;
        if (g_news.ver[0])
            snprintf(out->news_title, sizeof out->news_title, "Version %s is out", g_news.ver);
        else
            snprintf(out->news_title, sizeof out->news_title, "Looking for a newer version");
        snprintf(out->news_status, sizeof out->news_status, "%s", g_update_said);
        most = vr_draw_menu_news_max();
        if (g_news.scroll > most)
            g_news.scroll = most;
        if (g_news.scroll < 0)
            g_news.scroll = 0;
        out->news_scroll = g_news.scroll;
    }
    out->scroll_set = S.menu_open && g_mp.sdrag >= 0 && !g_mp.sbar ? g_mp.sfrac : -1.0f;
    out->tab_scroll_set = S.menu_open && g_mp.sdrag >= 0 && g_mp.sbar ? g_mp.sfrac : -1.0f;
    snprintf(out->help[0], sizeof out->help[0], "Grips|page  Trigger or A|select  Stick|move, change");
    snprintf(out->help[1], sizeof out->help[1], "B|close");
}

/* The menu as it is on page `page` with row `sel` highlighted, for a
 * preview drawn without a headset (vr_draw.c, RECOMP_VR_MENU_PREVIEW);
 * sel < 0 is RESUME. */
int vr_core_menu_preview_view(VrMenuView *out, int page, int sel)
{
    int keep_page = S.menu_page, keep_sel = S.menu_sel, keep_test = S.test_on, it[VR_MENU_ROWS], n;

    if (!page_shown(page))
        return 0;
    S.menu_page = page;
    n = page_items(page, it, NULL);
    S.menu_sel = sel < 0 || sel >= n ? n - 1 : sel;
    S.test_on = 0;
    vr_core_menu_view(out);
    out->open = 1;
    out->update = menu_update();        /* as the open menu shows it */
    S.menu_page = keep_page;
    S.menu_sel = keep_sel;
    S.test_on = keep_test;
    return 1;
}

#undef ROW

/* ── the menu pointer ─────────────────────────────────────────────────── */

/* xbox_vr_set_menu_tags. The highlight's and the items' extents are
 * measured by the renderer as they are drawn (vr_core_menu_note) and kept
 * at the end of each frame; the pointer works from the last frame's. */
static struct {
    uint32_t tag[2];                    /* highlight, items */
    float    acc[2][4];                 /* this frame's, being measured */
    int      acc_n[2];
    float    rect[2][4];                /* the last frame's: x0 y0 x1 y1, the title's pixels */
    int      ok[2];
    float    gw, gh;                    /* the title's screen */
    int      stable;                    /* frames the highlight has stayed where it is */
    int      hit;                       /* the gun hand points at the screen ... */
    float    u, v;                      /* ... here, from its top left corner */
    int      waiting, dir, blocked, block_row;
    float    from_y;
    double   press_t, click_until;
    int      trig_was;
    int      trace;                     /* RECOMP_VR_POINTER_TRACE=1: say where the highlight settles */
    volatile int cursor;                /* the title's cursor asked for it lately (countdown) */
    volatile int sees;                  /* the gun hand points at the screen ... */
    volatile float su, sv;              /* ... here */
    volatile int cursor_screen;         /* a title asked for its cursor lately, pointing or not (countdown) */
    volatile int aim;                   /* a title steers by the pointer lately (xbox_vr_screen_aim; countdown) */
    volatile int asees;                 /* the gun hand points at the screen, its size known or not ... */
    volatile float au, av;              /* ... here */
    int      dpad_dir;                  /* the off hand's stick as the d-pad: the direction held, -1 none */
    double   dpad_next;                 /* ... and when it is pressed again */
} g_ptr;

static void set_menu_tags_run(const void *p)
{
    const uint32_t *a = (const uint32_t *)p;
    const char *t = getenv("RECOMP_VR_POINTER_TRACE");

    g_ptr.tag[0] = a[0];
    g_ptr.tag[1] = a[0] ? a[1] : 0;
    g_ptr.trace = t && *t && strcmp(t, "0") != 0;
}

void xbox_vr_set_menu_tags(uint32_t highlight, uint32_t items)
{
    uint32_t a[2];

    a[0] = highlight;
    a[1] = items;
    VR_DEVICE_RUN(set_menu_tags_run, a);
}

uint32_t vr_core_menu_tag(int which)
{
    return which == 0 || which == 1 ? g_ptr.tag[which] : 0;
}

void vr_core_menu_note(int which, float x0, float y0, float x1, float y1)
{
    float *r;

    if (which < 0 || which > 1)
        return;
    r = g_ptr.acc[which];
    if (!g_ptr.acc_n[which]++) {
        r[0] = x0; r[1] = y0; r[2] = x1; r[3] = y1;
        return;
    }
    if (x0 < r[0]) r[0] = x0;
    if (y0 < r[1]) r[1] = y0;
    if (x1 > r[2]) r[2] = x1;
    if (y1 > r[3]) r[3] = y1;
}

void vr_core_menu_frame(float w, float h)
{
    int i, k;

    g_ptr.gw = w;
    g_ptr.gh = h;
    if (!g_ptr.tag[0])
        return;
    for (i = 0; i < 2; i++) {
        int ok = g_ptr.acc_n[i] > 0, same = ok && g_ptr.ok[i];
        for (k = 0; k < 4 && same; k++)
            same = fabsf(g_ptr.acc[i][k] - g_ptr.rect[i][k]) < 0.5f;
        if (i == 0)
            g_ptr.stable = same ? g_ptr.stable + 1 : 0;
        if (i == 0 && g_ptr.trace && ok && g_ptr.stable == 1)
            fprintf(stderr, "[VR] menu highlight at %.0f,%.0f..%.0f,%.0f (items %.0f..%.0f)\n",
                    g_ptr.acc[0][0], g_ptr.acc[0][1], g_ptr.acc[0][2], g_ptr.acc[0][3],
                    g_ptr.acc_n[1] ? g_ptr.acc[1][1] : -1.0f, g_ptr.acc_n[1] ? g_ptr.acc[1][3] : -1.0f);
        if (ok)
            memcpy(g_ptr.rect[i], g_ptr.acc[i], sizeof g_ptr.rect[i]);
        g_ptr.ok[i] = ok;
        g_ptr.acc_n[i] = 0;
    }
}

/* Where the gun hand's aim meets the virtual screen (placed as the
 * runtime places it: screen_dist ahead of where it came up, screen_deg
 * wide, 4:3). */
static int pointer_hit(int hand, VrPose aim, float *u, float *v)
{
    VrPose at, inv;
    VrV3 o, d, fw;
    double w, h, t;

    if (!S.v.valid || !S.v.hand_valid[hand] || !S.have_body || S.screen_dist <= 0.0)
        return 0;
    w = 2.0 * S.screen_dist * tan(S.screen_deg * 0.5 * M_PI / 180.0);
    h = w * 0.75;
    {
        VrPose sp = vr_core_screen_pose();
        at.q = sp.q;
        at.p = pose_apply(sp, v3(0, 0, -S.screen_dist));
    }
    inv = pose_inv(at);
    fw = q_rotate(aim.q, v3(0, 0, -1));
    o = pose_apply(inv, aim.p);
    d = v3_sub(pose_apply(inv, v3_add(aim.p, fw)), o);
    if (o.z <= 0.0 || d.z > -1e-6)
        return 0;
    t = -o.z / d.z;
    *u = (float)(0.5 + (o.x + t * d.x) / w);
    *v = (float)(0.5 - (o.y + t * d.y) / h);
    return *u >= 0.0f && *u <= 1.0f && *v >= 0.0f && *v <= 1.0f;
}

/* Once a frame on the virtual screen: 1 while the pointer is in use (its
 * trigger is A then, not the pad's trigger). The highlight is stepped one
 * row at a time, each step once it has stopped moving from the last; a
 * step that does not move it the way asked (the end of the list, a list
 * that wraps round or scrolls under it) stops the stepping until the
 * pointer goes to another row. The trigger pulled on another row is held
 * until the highlight gets there. */
static int pointer_update(const VrControls *c, int gun, double now)
{
    int trig = c->trigger[gun] > 0.6f, edge = trig && !g_ptr.trig_was;
    int in_list = 0, on_bar = 0;
    const float *b = g_ptr.rect[0];

    g_ptr.trig_was = trig;
    {
        float u = 0.0f, v = 0.0f;
        static AimSteady steady;
        /* A view steered by it (xbox_vr_screen_aim) has the hand as it is. */
        int on = pointer_hit(gun, S.v.aim[gun], &u, &v), sees;
        g_ptr.au = u;
        g_ptr.av = v;
        g_ptr.asees = on;
        u = v = 0.0f;
        on = pointer_hit(gun, aim_steady(&steady, gun, S.v.aim[gun], S.v.valid && S.v.hand_valid[gun]),
                         &u, &v);
        sees = g_ptr.gw > 0.0f && g_ptr.gh > 0.0f && on;
        g_ptr.su = u;
        g_ptr.sv = v;
        g_ptr.sees = sees;
        if (g_ptr.cursor > 0) {
            /* The title's own cursor follows the hand (xbox_vr_screen_cursor):
             * no dot, and the trigger is A, held while held. */
            g_ptr.cursor--;
            g_ptr.hit = 0;
            g_ptr.waiting = 0;
            g_ptr.click_until = 0.0;
            if (!sees)
                return 0;
            if (trig)
                S.pulse_until[B_A] = now + 0.03;
            return 1;
        }
        g_ptr.u = u;
        g_ptr.v = v;
        g_ptr.hit = sees && g_ptr.tag[0] && g_ptr.ok[0];
    }
    if (!g_ptr.hit) {
        g_ptr.waiting = 0;
        g_ptr.click_until = 0.0;
        return 0;
    }
    {
        float px = g_ptr.u * g_ptr.gw, py = g_ptr.v * g_ptr.gh, pitch = b[3] - b[1];
        int row;

        if (pitch < 8.0f)
            pitch = 8.0f;
        if (px >= b[0] - pitch && px <= b[2] + pitch) {
            float lo = b[1], hi = b[3];
            /* The list: the highlight and the other items' text (which
             * leaves out the one highlighted, drawn by another site). No
             * margin: below the last row's text is off the list, so the
             * pointer does not step a list that wraps round past its end. */
            if (g_ptr.ok[1]) {
                if (g_ptr.rect[1][1] < lo) lo = g_ptr.rect[1][1];
                if (g_ptr.rect[1][3] > hi) hi = g_ptr.rect[1][3];
            }
            in_list = py >= lo && py <= hi;
            on_bar = in_list && py >= b[1] && py <= b[3];
        }
        row = (int)floorf(py / pitch);
        if (g_ptr.blocked && row != g_ptr.block_row)
            g_ptr.blocked = 0;
        if (g_ptr.waiting) {
            float moved = b[1] - g_ptr.from_y;
            if (fabsf(moved) >= 1.0f && g_ptr.stable >= 3) {
                g_ptr.waiting = 0;
                if ((moved > 0.0f) != (g_ptr.dir > 0)) {
                    /* It wrapped round: the step taken back. */
                    S.pulse_until[g_ptr.dir > 0 ? B_UP : B_DOWN] = now + 0.05;
                    g_ptr.blocked = 1;
                    g_ptr.block_row = row;
                } else {
                    haptic(gun, 0.12f, 0.012f, 0.0f);
                }
            } else if (now - g_ptr.press_t > 0.4) {
                g_ptr.waiting = 0;              /* it did not move */
                g_ptr.blocked = 1;
                g_ptr.block_row = row;
            }
        } else if (in_list && !on_bar && !g_ptr.blocked && g_ptr.stable >= 3) {
            g_ptr.dir = py > b[3] ? 1 : -1;
            S.pulse_until[g_ptr.dir > 0 ? B_DOWN : B_UP] = now + 0.05;
            g_ptr.waiting = 1;
            g_ptr.from_y = b[1];
            g_ptr.press_t = now;
        }
    }
    if (edge) {
        if (in_list && !on_bar && !g_ptr.blocked)
            g_ptr.click_until = now + 1.0;
        else
            S.pulse_until[B_A] = now + 0.08;
    }
    if (g_ptr.click_until > now && on_bar && !g_ptr.waiting) {
        S.pulse_until[B_A] = now + 0.08;
        g_ptr.click_until = 0.0;
    }
    return 1;
}

void xbox_vr_set_screen_dpad(int on)
{
    S.screen_dpad = on ? 1 : 0;
}

void xbox_vr_set_title_menu(int on)
{
    on = on ? 1 : 0;
    if (on != S.title_menu)
        fprintf(stderr, "[VR] the title's menu over the stereo view %s: the controllers %s\n",
                on ? "up" : "gone", on ? "are the plain pad, the guns where the title puts them"
                                       : "and guns are the player's again");
    S.title_menu = on;
}

int xbox_vr_screen_cursor(float *x, float *y)
{
    g_ptr.cursor_screen = 30;           /* its screen is up, whether or not it is pointed at */
    if (!g_ptr.sees || S.menu_open || S.mode == XBOX_VR_MODE_STEREO)
        return 0;
    g_ptr.cursor = 30;                  /* about a quarter of a second of controls */
    *x = g_ptr.su * g_ptr.gw;
    *y = g_ptr.sv * g_ptr.gh;
    return 1;
}

int xbox_vr_screen_aim(float *u, float *v)
{
    g_ptr.aim = 30;                     /* about a quarter of a second of the triggers */
    if (!g_ptr.asees || S.menu_open || S.mode == XBOX_VR_MODE_STEREO)
        return 0;
    *u = g_ptr.au;
    *v = g_ptr.av;
    return 1;
}

int vr_core_pointer(float *u, float *v)
{
    if (!g_ptr.hit || S.menu_open || S.mode == XBOX_VR_MODE_STEREO)
        return 0;
    *u = g_ptr.u;
    *v = g_ptr.v;
    return 1;
}

/* ── the VR menu's button beside the virtual screen ──
 *
 * Both sticks clicked opens the VR menu, and nothing on the screen says so.
 * While the title's frames are on the virtual screen, a button to its right
 * says it and opens it: pointed at with either hand it lights (a tick on
 * that hand as it does), and that hand's trigger opens the menu; the
 * trigger goes nowhere else while it points there. Not shown while the menu
 * is open. Sized by the screen's distance, not its width, so it reads the
 * same at every SCREEN SIZE; a little way off the screen's right edge,
 * level with its middle, and turned about its upright to face where the
 * screen was put from. */
#define SB_WIDE   0.18                  /* its width, of the screen's distance */
#define SB_TALL   (216.0 / 512.0)       /* its height, of its width: its image's (vr_openxr.c) */
#define SB_GAP    0.06                  /* off the screen's edge, of the screen's distance */
#define SB_SLACK  1.15                  /* a pointer this far past its edges still finds it */

static int g_sb_lit = -1;               /* the hand pointing at it, or -1 */

static int screen_button_at(VrPose *at, double *w, double *h)
{
    VrPose sp;
    double d = S.screen_dist, cx;

    if (S.mode == XBOX_VR_MODE_STEREO || S.menu_open || !S.have_body || d <= 0.0)
        return 0;
    sp = vr_core_screen_pose();
    *w = SB_WIDE * d;
    *h = *w * SB_TALL;
    cx = d * tan(S.screen_deg * 0.5 * M_PI / 180.0) + SB_GAP * d + *w * 0.5;
    at->q = q_norm(q_mul(sp.q, q_from_yaw(atan2(-cx, d))));
    at->p = pose_apply(sp, v3(cx, 0.0, -d));
    return 1;
}

/* A hand's aim on the button, as pointer_hit finds the screen. */
static int screen_button_hit(int hand, const VrPose *at, double w, double h)
{
    VrPose inv;
    VrV3 o, d, fw;
    double t;

    if (!S.v.valid || !S.v.hand_valid[hand])
        return 0;
    inv = pose_inv(*at);
    fw = q_rotate(S.v.aim[hand].q, v3(0, 0, -1));
    o = pose_apply(inv, S.v.aim[hand].p);
    d = v3_sub(pose_apply(inv, v3_add(S.v.aim[hand].p, fw)), o);
    if (o.z <= 0.0 || d.z > -1e-6)
        return 0;
    t = -o.z / d.z;
    return fabs(o.x + t * d.x) <= w * 0.5 * SB_SLACK && fabs(o.y + t * d.y) <= h * 0.5 * SB_SLACK;
}

/* Once a frame on the virtual screen: 1 if it opened the menu. The trigger
 * of the hand pointing at it is taken out of `c`. */
static int screen_button_update(VrControls *c)
{
    VrPose at;
    double w, h;
    int gun = S.left_handed ? 0 : 1, lit = -1, k;

    if (screen_button_at(&at, &w, &h))
        for (k = 0; k < 2 && lit < 0; k++)
            if (screen_button_hit(k ? gun ^ 1 : gun, &at, w, h))
                lit = k ? gun ^ 1 : gun;
    if (lit >= 0 && lit != g_sb_lit)
        haptic(lit, 0.25f, 0.02f, 0.0f);
    g_sb_lit = lit;
    if (lit < 0)
        return 0;
    if (c->trigger[lit] > 0.6f && S.prev.trigger[lit] <= 0.6f) {
        fprintf(stderr, "[VR] the VR menu opened by its button beside the screen (the %s hand)\n",
                lit ? "right" : "left");
        haptic(lit, 0.5f, 0.05f, 0.0f);
        g_sb_lit = -1;
        menu_set_open(1);
        return 1;
    }
    c->trigger[lit] = 0.0f;
    return 0;
}

int vr_core_screen_button(VrScreenButton *out)
{
    double w, h;

    if (!screen_button_at(&out->pose, &w, &h))
        return 0;
    out->w = (float)w;
    out->h = (float)h;
    out->lit = g_sb_lit >= 0;
    return 1;
}

/* MEASURE SETTINGS (the DEVELOPER page): in play, once the menu closes, each
 * setting the renderer changes as it runs is tried in turn -- from what the
 * player has set, one at a time -- for a few seconds, and the GPU's and the
 * title's time a frame logged for each ("[VR] measure"), then what was set
 * is put back. A short buzz on both hands at the start, a long one at the end. Stand
 * still somewhere busy. (Eye resolution and anti-aliasing take a restart:
 * not measured here.) What the presets are set from. */
enum { MF_NONE, MF_FOV, MF_POOLS, MF_SHADOWS, MF_AO, MF_GLOWS, MF_OWN, MF_SHARPEN, MF_ANISO, MF_GPU };
static const struct { const char *name; int field, value; } k_meas[] = {
    { "as set",                 MF_NONE,    0 },
    { "foveation off",          MF_FOV,     0 },
    { "foveation high",         MF_FOV,     3 },
    { "light pools off",        MF_POOLS,   0 },
    { "light shadows off",      MF_SHADOWS, 0 },
    { "light glows off",        MF_GLOWS,   0 },
    { "lights: the game's",     MF_OWN,     0 },
    { "sharpening quality",     MF_SHARPEN, 2 },
    { "anisotropic off",        MF_ANISO,   1 },
    { "GPU level boost",        MF_GPU,     3 },
    { "as set, again",          MF_NONE,    0 },
};
#define MEAS_STEPS ((int)(sizeof k_meas / sizeof k_meas[0]))
#define MEAS_SETTLE_S 2.0
#define MEAS_TAKE_S   3.0

static void meas_set(int step)
{
    PerfSet v = S.meas.base;
    int x = k_meas[step].value;

    switch (k_meas[step].field) {
    case MF_FOV:     v.fov = x; break;
    case MF_POOLS:   v.pools = x; break;
    case MF_SHADOWS: v.shadows = x; break;
    case MF_AO:      v.ao = x; break;
    case MF_GLOWS:   v.glows = x; break;
    case MF_OWN:     v.own = x; break;
    case MF_SHARPEN: v.sharpen = x; break;
    case MF_ANISO:   v.aniso = x; break;
    case MF_GPU:     v.gpu = x; break;
    default: break;
    }
    /* Only what changes as it runs: the eyes' size and samples stay. */
    v.eye = S.eye_scale;
    v.msaa = S.msaa >= 3 ? 4 : S.msaa >= 2 ? 2 : 1;
    perf_put(&v);
}

static void meas_end(const char *why)
{
    int k;

    perf_put(&S.meas.base);
    S.meas.on = 0;
    fprintf(stderr, "[VR] measure settings: %s; a frame's GPU / title time, ms (from \"as set\"):\n", why);
    for (k = 0; k < S.meas.step && k < MEAS_STEPS; k++)
        fprintf(stderr, "[VR] measure  %-24s %5.2f / %5.2f   (%+.2f / %+.2f)\n", k_meas[k].name,
                S.meas.res[k][0], S.meas.res[k][1], S.meas.res[k][0] - S.meas.res[0][0],
                S.meas.res[k][1] - S.meas.res[0][1]);
    S.meas.step = -1;
}

static void meas_tick(double now_s)
{
    VrPerf p;
    double t;

    if (!S.meas.on)
        return;
    if (S.menu_open) {
        if (S.meas.step >= 0)
            meas_end("stopped (the menu opened)");
        return;
    }
    if (S.meas.step < 0) {
        perf_get(&S.meas.base);
        S.meas.step = 0;
        S.meas.t0 = now_s;
        S.meas.n = 0;
        S.meas.gpu = S.meas.cpu = 0.0;
        meas_set(0);
        haptic(0, 0.4f, 0.08f, 0.0f);
        haptic(1, 0.4f, 0.08f, 0.0f);
        fprintf(stderr, "[VR] measure settings: started, %d steps of %.0f s\n", MEAS_STEPS,
                MEAS_SETTLE_S + MEAS_TAKE_S);
        return;
    }
    t = now_s - S.meas.t0;
    if (t >= MEAS_SETTLE_S) {
        vr_rt_perf(&p);
        S.meas.gpu += p.gpu_ms;
        S.meas.cpu += p.title_frame_ms;
        S.meas.n++;
    }
    if (t < MEAS_SETTLE_S + MEAS_TAKE_S)
        return;
    S.meas.res[S.meas.step][0] = S.meas.n ? S.meas.gpu / S.meas.n : 0.0;
    S.meas.res[S.meas.step][1] = S.meas.n ? S.meas.cpu / S.meas.n : 0.0;
    fprintf(stderr, "[VR] measure %d/%d %s: GPU %.2f ms, title %.2f ms a frame\n", S.meas.step + 1,
            MEAS_STEPS, k_meas[S.meas.step].name, S.meas.res[S.meas.step][0], S.meas.res[S.meas.step][1]);
    if (++S.meas.step >= MEAS_STEPS) {
        meas_end("done");
        haptic(0, 0.6f, 0.4f, 0.0f);
        haptic(1, 0.6f, 0.4f, 0.0f);
        S.meas.t0 = now_s;
        return;
    }
    S.meas.t0 = now_s;
    S.meas.n = 0;
    S.meas.gpu = S.meas.cpu = 0.0;
    meas_set(S.meas.step);
}

void vr_core_set_controls(const VrControls *in, double now_s)
{
    VrControls c = *in;
    int gun = S.left_handed ? 0 : 1, off = gun ^ 1;
    int a = S.left_handed ? c.x : c.a;        /* the gun hand's lower button */
    int i;

    read_settings();
    /* The VISUALS page's grade, onto what the headset is shown (every
     * picture the display resolves: the eyes and the virtual screen). */
    d3d8_display_set_grade((float)S.vis_bright, (float)S.vis_contrast, (float)S.vis_colour,
                           (float)S.vis_gamma, (float)S.vis_warmth);
    g_ptr.sees = 0;                     /* until the virtual screen's controls say again */
    if (!S.store_applied && ++S.store_tick % 90 == 0)
        menu_store_try_apply();
    {
        /* What this run is measured under, said once: a few seconds in, when
         * the kept choices are in (or there are none: a first start) and
         * the title has given its rows. */
        static int calls, said;
        if (!said && ++calls >= 240) {
            said = 1;
            vr_core_log_settings(S.store_applied ? "the start, the VR menu's kept choices in"
                                                 : "the start, nothing kept by the VR menu");
        }
    }
    meas_tick(now_s);
    S.prev = S.c;
    S.c = c;
    S.last_now = S.now;
    S.now = now_s;
    if (S.menu_dirty && S.now >= S.menu_save_due)
        menu_store_save("menu edits");
    S.buttons = 0;
    breath_tick();
    memset(S.analog, 0, sizeof S.analog);
    memset(S.sticks, 0, sizeof S.sticks);

    /* Both sticks clicked: the VR menu, open or closed, and nothing else.
     * (Recentring is in it, and on the headset's own button.) */
    if (S.menu_open && S.test_on) {
        test_input(&c, now_s);          /* every control tested, both sticks too */
        return;
    }
    if (c.stick_click[0] && c.stick_click[1]) {
        if (!(S.prev.stick_click[0] && S.prev.stick_click[1]))
            menu_set_open(!S.menu_open);
        return;
    }
    if (S.menu_open) {
        menu_input(&c, now_s);          /* the pad stays at rest */
        return;
    }

    /* (The off hand's grip held was once the plain pad -- its stick the
     * d-pad, the buttons the pad's own, the menu button Back -- for screens
     * the shooter's layout could not drive. Taken out as no longer needed:
     * the virtual screen's d-pad below drives those, and nothing presses
     * Back now. That grip is the off hand's own again: TWO HANDS, or with
     * two guns its gun's second fire.) */

    if (S.mode != XBOX_VR_MODE_STEREO || S.title_menu) {
        /* The virtual screen: the Touch controllers are the pad, and the
         * gun hand the menu pointer where the title shows a highlight. The
         * VR menu's button beside it first: opened by it, nothing else this
         * frame, as with both sticks.
         *
         * And the title's own menu over the stereo view
         * (xbox_vr_set_title_menu): the same pad, with no screen to point
         * at, so no pointer and no screen button. In play, A tapped is the
         * next weapon (TimeSplitters 2: the d-pad's right, its menu's next
         * page) and the title's A is on X, so a menu over a running game
         * could not be chosen from with A. The triggers, grips and stick
         * clicks are left out: they fire, and the hands are not the
         * player's while it is up. */
        int pointing = 0, menu = S.mode == XBOX_VR_MODE_STEREO;
        if (!menu) {
            if (screen_button_update(&c))
                return;
            pointing = pointer_update(&c, gun, now_s);
        }
        S.sticks[0] = axis(c.stick_x[0]);
        S.sticks[1] = axis(c.stick_y[0]);
        S.sticks[2] = axis(c.stick_x[1]);
        S.sticks[3] = axis(c.stick_y[1]);
        if (g_ptr.cursor_screen > 0 || S.screen_dpad || menu) {
            /* The off hand's stick is the d-pad on the virtual screen
             * (xbox_vr_set_screen_dpad), and while a title's cursor is on
             * the hand (xbox_vr_screen_cursor) -- pushed it presses once,
             * held it repeats, and the stick itself reads as at rest, so a
             * menu that takes both does not step twice. The Touch
             * controllers have no d-pad, and screens that take only it
             * could not be moved through otherwise: TimeSplitters 2's
             * MapMaker (its Beginner/Advanced choice, its categories), the
             * handheld's games. */
            double sx = c.stick_x[off], sy = c.stick_y[off];
            int dir = sx > 0.6 ? B_RIGHT : sx < -0.6 ? B_LEFT : sy > 0.6 ? B_UP : sy < -0.6 ? B_DOWN : -1;
            S.sticks[off ? 2 : 0] = 0;
            S.sticks[off ? 3 : 1] = 0;
            if (dir != g_ptr.dpad_dir) {
                g_ptr.dpad_dir = dir;
                if (dir >= 0) {
                    S.pulse_until[dir] = now_s + 0.06;
                    g_ptr.dpad_next = now_s + 0.45;
                }
            } else if (dir >= 0 && now_s >= g_ptr.dpad_next) {
                S.pulse_until[dir] = now_s + 0.06;
                g_ptr.dpad_next = now_s + 0.18;
            }
            if (g_ptr.cursor_screen > 0)
                g_ptr.cursor_screen--;
        } else {
            g_ptr.dpad_dir = -1;
        }
        if (c.a) press(B_A);
        if (c.b) press(B_B);
        if (c.x) press(B_X);
        if (c.y) press(B_Y);
        if (c.menu) press(B_START);
        if (menu) {
            /* Leaving it: fire waits for both triggers to be let go (as
             * after the wheel), the A held as it went is not a tap of the
             * next weapon when let go, and no turn's vignette is left on. */
            S.fire_lock = 1;
            if (a)
                S.a_consumed = 1;
            S.vig = 0.0;
            g_ptr.aim = 0;
        } else {
            S.analog[6] = trig(c.trigger[0]);
            S.analog[7] = trig(c.trigger[1]);
            if (c.squeeze[0] > 0.6f) press(B_WHITE);
            if (c.squeeze[1] > 0.6f) press(B_BLACK);
            if (c.stick_click[0]) press(B_LTHUMB);
            if (c.stick_click[1]) press(B_RTHUMB);
        }
        if (g_ptr.aim > 0) {
            /* A view steered by the pointer (xbox_vr_screen_aim): the gun
             * hand's trigger is the right trigger, as in play, also
             * left-handed. */
            g_ptr.aim--;
            S.analog[7] = trig(c.trigger[gun]);
            S.analog[6] = trig(c.trigger[gun ^ 1]);
            if (pointing)
                S.analog[7] = 0;        /* the trigger is the pointer's A */
        } else if (pointing) {
            S.analog[gun ? 7 : 6] = 0;  /* the trigger is the pointer's A */
        }
        for (i = 0; i < B_COUNT; i++)
            if (S.pulse_until[i] > now_s)
                press(i);
        if (S.open)
            wheel_close(0);
        S.a_was = a;
        return;
    }

    /* A: held opens the wheel, tapped cycles. */
    if (a && !S.a_was) {
        S.a_down_at = now_s;
        S.a_consumed = 0;
    }
    if (a && !S.open && !S.a_consumed && now_s - S.a_down_at >= WHEEL_HOLD_S && S.nitems > 0) {
        wheel_open();
        S.a_consumed = 1;
    }
    if (!a && S.a_was) {
        if (S.open)
            wheel_close(1);
        else if (!S.a_consumed)
            S.pulse_until[bound(C_A_TAP)] = now_s + TAP_PULSE_S;
    }
    S.a_was = a;

    if (S.open) {
        ring_point(&c, off);
    } else {
        /* Fire waits for both triggers to be let go after the wheel. */
        if (S.fire_lock && c.trigger[0] < 0.1f && c.trigger[1] < 0.1f)
            S.fire_lock = 0;
        if (!S.fire_lock) {
            S.analog[7] = trig(c.trigger[gun]);
            if (bound(C_LTRIG) == B_LT)
                S.analog[6] = trig(c.trigger[off]);
            else if (c.trigger[off] > 0.6f)
                press(bound(C_LTRIG));
        }
    }
    /* Walking, with the off hand's stick: also while the hand wheel is
     * open, which picks with the gun hand (ring_point) -- but not while it
     * falls back to that stick because the gun hand is not tracked. */
    if (!S.open || S.v.hand_valid[S.hand]) {
        S.sticks[0] = axis(c.stick_x[off]);
        S.sticks[1] = axis(c.stick_y[off]);
    }

    /* Turning, with the gun hand's stick. */
    {
        double tx = c.stick_x[gun];
        if (S.snap > 0) {
            if (fabs(tx) < 0.1)
                S.snap_armed = 1;
            else if (S.snap_armed && fabs(tx) > 0.5) {
                S.snap_armed = 0;
                S.turn_pending += (tx > 0 ? -1.0 : 1.0) * S.snap * M_PI / 180.0;
            }
        } else if (S.title_turns && fabs(tx) > STICK_DEAD) {
            double dt = S.now - S.last_now;
            if (dt > 0 && dt < 0.1)
                S.turn_pending -= tx * S.smooth_speed * M_PI / 180.0 * dt;
        }
        if (!S.title_turns)
            S.sticks[2] = axis(c.stick_x[gun]);  /* the title's own stick turn */
        {
            /* COMFORT VIGNETTE: how much, from the smooth turn and the move
             * stick, eased in and out over about 0.15 s. A snap turn moves
             * nothing the eye follows, so it adds none. */
            double dt = S.now - S.last_now, want = 0.0, mx = c.stick_x[off], my = c.stick_y[off];
            double mv = sqrt(mx * mx + my * my);
            if (S.snap <= 0 && fabs(tx) > STICK_DEAD)
                want = fabs(tx);
            if (mv > STICK_DEAD && mv * 0.8 > want)
                want = mv * 0.8;
            if (want > 1.0)
                want = 1.0;
            if (S.open || S.menu_open || S.mode != XBOX_VR_MODE_STEREO)
                want = 0.0;
            if (dt > 0 && dt < 0.1) {
                double step = dt / 0.15;
                S.vig += want > S.vig ? fmin(step, want - S.vig) : -fmin(step, S.vig - want);
            }
        }
    }

    /* FLICK RELOAD: the gun hand flicked sharply down, as a reload is
     * shaken in, presses what B does (the game's reload). With PUNCH's
     * MOTION on, a hand's hit can come down the same way -- a chop at an
     * enemy with the gun, or with TimeSplitters 2's handheld, where B held
     * opens its retro games (a hit with it opened the retro games menu) --
     * so the press waits FLICK_WAIT_S and is dropped if that hand was
     * moving as a hit does (faster than FLICK_HIT_SPEED) or a punch or
     * swing came within FLICK_HIT_S of it. */
    if (S.flick && S.v.hand_valid[gun]) {
        VrV3 fw = q_rotate(aim_untipped(gun), v3(0, 0, -1));
        double pitch = asin(fw.y < -1 ? -1 : fw.y > 1 ? 1 : fw.y), dt = now_s - S.flick_t;
        if (dt > 0.0 && dt < 0.1) {
            double rate = (pitch - S.flick_pitch) / dt;
            if (rate < -7.0 && pitch < -0.35 && now_s >= S.flick_next) {
                S.flick_next = now_s + 0.8;
                if (S.punch) {
                    S.flick_at = now_s;
                    S.flick_hand = gun;
                    S.flick_fast = S.hand_speed[gun] > FLICK_HIT_SPEED;
                } else {
                    S.pulse_until[bound(C_B)] = now_s + TAP_PULSE_S;
                    haptic(gun, 0.3f, 0.03f, 0.0f);
                }
            }
        }
        S.flick_pitch = pitch;
        S.flick_t = now_s;
    } else {
        S.flick_at = 0.0;
    }
    /* PUNCH: a hand thrown forward from the head, fast, is a punch with that
     * hand (xbox_vr_take_punch; the title uses it when it is unarmed). Its
     * reach is along the way the head faces, level, so a hook or an
     * uppercut thrown that way counts and a hand swung by the side does not. */
    if (S.punch && S.v.valid) {
        VrV3 fwd = q_rotate(q_from_yaw(q_yaw(S.v.head.q)), v3(0, 0, -1));
        int h;
        for (h = 0; h < 2; h++) {
            double reach, dt = now_s - S.punch_t[h];
            if (!S.v.hand_valid[h]) {
                S.punch_t[h] = 0.0;
                S.swing_t[h] = 0.0;     /* no speed from a jump when it is found again */
                continue;
            }
            reach = v3_dot(v3_sub(S.v.grip[h].p, S.v.head.p), fwd);
            if (dt > 0.0 && dt < 0.1) {
                double speed = (reach - S.punch_reach[h]) / dt;
                if (speed > PUNCH_SPEED && reach > PUNCH_REACH && now_s >= S.punch_next[h]) {
                    S.punch_hand = h + 1;
                    S.punch_at = now_s;
                    S.punch_next[h] = now_s + 0.3;
                    S.swing_next[h] = now_s + 0.3;  /* one hit, not a punch and a swing */
                    haptic(h, 0.6f, 0.05f, 0.0f);
                }
            }
            S.punch_reach[h] = reach;
            S.punch_t[h] = now_s;
            /* SWING: the hand moving fast any way in front of the head -- a
             * gun swung across, a slap (xbox_vr_take_swing; the gun's hit
             * from its side too). Faster than a punch must be, so that
             * bringing a gun round to aim is not one. No tick here: the hit,
             * if any, has its own. */
            dt = now_s - S.swing_t[h];
            S.hand_speed[h] = 0.0;
            if (S.swing_t[h] > 0.0 && dt > 0.0 && dt < 0.1) {
                double speed = v3_len(v3_sub(S.v.grip[h].p, S.swing_p[h])) / dt;
                S.hand_speed[h] = speed;
                if (speed > SWING_SPEED && reach > SWING_REACH && now_s >= S.swing_next[h]) {
                    S.swing_hand = h + 1;
                    S.swing_at = now_s;
                    S.swing_next[h] = now_s + 0.3;
                }
            }
            S.swing_p[h] = S.v.grip[h].p;
            S.swing_t[h] = now_s;
        }
    }
    /* A flick waiting (FLICK RELOAD above): a reload once it is plainly not
     * a hit. */
    if (S.flick_at > 0.0) {
        int h = S.flick_hand;
        if (S.hand_speed[h] > FLICK_HIT_SPEED)
            S.flick_fast = 1;
        if (S.flick_fast || fabs(S.punch_at - S.flick_at) < FLICK_HIT_S ||
            fabs(S.swing_at - S.flick_at) < FLICK_HIT_S) {
            S.flick_at = 0.0;           /* a hit coming down, not a reload */
        } else if (now_s - S.flick_at >= FLICK_WAIT_S) {
            S.flick_at = 0.0;
            S.pulse_until[bound(C_B)] = now_s + TAP_PULSE_S;
            haptic(h, 0.3f, 0.03f, 0.0f);
        }
    }
    if (S.left_handed ? c.y : c.b)           press(bound(C_B));
    if (S.left_handed ? c.a : c.x)           press(bound(C_X));
    if (S.left_handed ? c.b : c.y)           press(bound(C_Y));
    if (c.squeeze[0] > 0.6f)                 press(bound(C_LGRIP));
    if (c.squeeze[1] > 0.6f)                 press(bound(C_RGRIP));
    if (c.stick_click[off])                  press(bound(C_LCLICK));
    if (c.stick_click[gun])                  press(bound(C_RCLICK));
    if (bound(C_RCLICK) == B_NONE)
        breath_try(&c);
    if (c.menu)                              press(bound(C_MENU));
    for (i = 0; i < B_COUNT; i++)
        if (S.pulse_until[i] > now_s)
            press(i);
}

/* xbox_vr_hold_pad: what the title read last, given again while held
 * (xbox_vr_pad_merge). A title finds a new press by comparing one read with
 * the one before, so a press first read in a frame that does not step its
 * world is over by the frame that does. */
static struct {
    int      on, have;
    uint16_t buttons;
    uint8_t  analog[8];
    int16_t  sticks[4];
} g_pad_held;
static int g_world_paced;

void xbox_vr_hold_pad(int on) { g_pad_held.on = on ? 1 : 0; }
void xbox_vr_set_world_paced(int on) { g_world_paced = on ? 1 : 0; }
int  xbox_vr_world_paced(void) { return g_world_paced; }
int  xbox_vr_full_rate_holds(void) { return vr_rt_full_rate_holds(); }

/* The pad about to be read: kept, or while held, what was kept in its place. */
static void pad_hold(uint16_t *buttons, uint8_t analog[8], int16_t sticks[4])
{
    if (S.menu_open || !g_pad_held.on || !g_pad_held.have) {
        g_pad_held.buttons = *buttons;
        memcpy(g_pad_held.analog, analog, 8);
        memcpy(g_pad_held.sticks, sticks, sizeof g_pad_held.sticks);
        g_pad_held.have = 1;
        return;
    }
    *buttons = g_pad_held.buttons;
    memcpy(analog, g_pad_held.analog, 8);
    memcpy(sticks, g_pad_held.sticks, 4 * sizeof(int16_t));
}

/* What a hand should feel now: the loudest of its buzzes and its levels
 * (and the title's pad motors, unless it says what each hand feels), times
 * HAPTICS. Something is sent only when it changes -- a new buzz, a level
 * moved, a frequency -- or what was sent is about to run out; a level is
 * sent for 50 ms and renewed. */
int vr_core_take_haptic(int hand, float *amplitude, float *seconds, float *freq)
{
    double now = S.now, end = 0.0, newest = -1.0;
    float best = 0.0f, f = 0.0f, gain;
    int k;

    if (hand < 0 || hand > 1)
        return 0;
    read_settings();
    for (k = 0; k < 6; k++)
        if (S.hap[hand].v[k].start < 0.0) { /* asked for since the last take */
            S.hap[hand].v[k].start = now;
            S.hap[hand].v[k].end += now;
        }
    gain = k_haptic_gain[S.haptics & 3];
    for (k = 0; k < 6; k++)
        if (S.hap[hand].v[k].end > now) {
            if (S.hap[hand].v[k].start > newest)
                newest = S.hap[hand].v[k].start;
            if (S.hap[hand].v[k].amp > best) {
                best = S.hap[hand].v[k].amp;
                f = S.hap[hand].v[k].freq;
                end = S.hap[hand].v[k].end;
            }
        }
    for (k = 0; k < XBOX_VR_HAPTIC_LEVELS; k++)
        if (now - S.hap[hand].lv[k].at < 0.1 && S.hap[hand].lv[k].val > best) {
            best = S.hap[hand].lv[k].val;
            f = S.hap[hand].lv[k].freq;
            end = now + 0.05;
        }
    if (!S.title_haptics) {
        /* The title's pad rumble: the fast motor on the gun hand, the slow
         * one on both, softer. */
        float rumble = (hand == (S.left_handed ? 0 : 1) ? S.rumble_r : S.rumble_l * 0.5f) / 65535.0f;
        if (S.rumble_l / 65535.0f * 0.6f > rumble)
            rumble = S.rumble_l / 65535.0f * 0.6f;
        if (rumble > 0.02f && rumble > best) {
            best = rumble;
            f = 0.0f;
            end = now + 0.05;
        }
    }
    best *= gain;
    if (best > 1.0f)
        best = 1.0f;
    if (best < 0.04f)
        return 0;                       /* what was sent runs out by itself */
    /* S.now moves once a title frame, not once a headset frame: renew while
     * more than a title frame of what was sent is left, and once a title
     * frame at most (its later headset frames see the same now). */
    if (newest <= S.hap[hand].sent_at && fabsf(best - S.hap[hand].sent_amp) <= 0.05f &&
        f == S.hap[hand].sent_freq &&
        (now <= S.hap[hand].sent_at || S.hap[hand].sent_end - now > 0.035))
        return 0;                       /* felt already */
    S.hap[hand].sent_amp = best;
    S.hap[hand].sent_freq = f;
    S.hap[hand].sent_at = now;
    S.hap[hand].sent_end = end;
    *amplitude = best;
    *seconds = (float)(end - now > 0.005 ? end - now : 0.005);
    *freq = f;                          /* 0: the runtime's default */
    return 1;
}

/* ── the stereo registers ─────────────────────────────────────────────── */

/* The eye's view of the title's camera space: camera -> eye, in the
 * title's axes and units. */
static VrM4 eye_delta(int eye)
{
    VrPose e = pose_mul(pose_inv(S.cam), eye < 2 ? S.v.eye[eye] : S.scope_cam);   /* in camera space */
    return m4_from_pose(pose_inv(e), S.upm, S.flip_z);
}

/* The gun in `hand` in the title's camera space: from its anchor to the hand. */
static VrM4 gun_matrix(int hand)
{
    VrPose g;
    VrM4 h, t, r;
    double k = S.recoil[hand];

    /* A hand not tracked, or the title's menu up over the stereo view
     * (xbox_vr_set_title_menu): the gun where the title put it, in front
     * of its camera. Whatever else the near-plane rule takes for the gun
     * goes there too: TimeSplitters 2's menu draws its bars in 3D through
     * a near plane far nearer than the world's, and they went to the hand,
     * turning as the gun was turned. */
    if (!S.v.hand_valid[hand] || S.title_menu)
        return m4_ident();
    /* The aim ray's direction, at the grip: a gun held as one is. */
    g.q = S.v.aim[hand].q;
    g.p = S.v.grip[hand].p;
    if (k > 0.001) {
        VrPose kick;
        kick.q = q_axis_angle(v3(1, 0, 0), k * 8.0 * M_PI / 180.0);
        kick.p = v3(0, 0, k * 0.03);
        g = pose_mul(g, kick);
    }
    {
        VrPose off = pose_ident();
        off.p = v3(S.gun_offset[0], S.gun_offset[1], S.gun_offset[2]);
        g = pose_mul(g, off);
    }
    g = pose_mul(pose_inv(S.cam), g);
    h = m4_from_pose(g, S.upm, S.flip_z);
    {
        VrM4 sc = m4_ident();
        sc.m[0][0] = sc.m[1][1] = sc.m[2][2] = (S.gun_scale > 0.05 ? S.gun_scale : 1.0) *
            (S.gun_title_scale[hand] > 0.05 ? S.gun_title_scale[hand] : 1.0);
        h = m4_mul(&h, &sc);
    }
    t = m4_translate(-S.anchor[hand][0], -S.anchor[hand][1], -S.anchor[hand][2]);
    r = m4_mul(&h, &t);
    return r;
}

/* An eye's projection, built on the title's: its depth rows kept, its x and
 * y rows made from the eye's field of view. */
static void eye_projection(int eye, const float *in, float *out)
{
    double tl, tr, tu, td;
    if (eye < 2) {
        tl = S.v.tan_l[eye]; tr = S.v.tan_r[eye]; tu = S.v.tan_u[eye]; td = S.v.tan_d[eye];
    } else {
        /* The scope: square in the layer's pixels (the layer is an eye's
         * size, about as wide as tall: the runtime crops it square). */
        tu = S.scope_t; td = -S.scope_t; tr = S.scope_t; tl = -S.scope_t;
    }
    double sx = in[0] < 0 ? -1.0 : 1.0, sy = in[5] < 0 ? -1.0 : 1.0;
    const float *w = in + 12;               /* row 3: what becomes w */
    int j;

    S.flip_z = w[2] >= 0;                   /* w = +z: left-handed view space */
    memcpy(out, in, 16 * sizeof(float));
    for (j = 0; j < 4; j++) {
        double ex = j == 0 ? 1.0 : 0.0, ey = j == 1 ? 1.0 : 0.0;
        out[j]     = (float)(sx * (2.0 / (tr - tl) * ex - (tr + tl) / (tr - tl) * w[j]));
        out[4 + j] = (float)(sy * (2.0 / (tu - td) * ey - (tu + td) / (tu - td) * w[j]));
    }
    if (eye == 2) {
        /* Into the layer's top-left corner, a part s of it each way: x from
         * -1 to 2s - 1, y from 1 - 2s to 1 (y up). The shaders clip the
         * rest (vr_eye_cull) and the lens reads only the corner. */
        double s = vr_core_scope_rect();
        for (j = 0; j < 4; j++) {
            out[j]     = (float)(s * out[j] + (s - 1.0) * w[j]);
            out[4 + j] = (float)(s * out[4 + j] + (1.0 - s) * w[j]);
        }
    }
}

double vr_core_scope_rect(void)
{
    return S.scope_fraction > 0 ? S.scope_fraction : 0.375;
}

void vr_core_draw_registers(int eye, const float *in, float *out, int has_proj,
                            int reads_proj, int groups, uint32_t group_mask, int tag)
{
    VrM4 d = eye_delta(eye), m, r;
    int g, off = has_proj ? 16 : 0;

    memcpy(out, in, (size_t)(off + groups * 16) * sizeof(float));
    if (has_proj && reads_proj)
        eye_projection(eye, in, out);
    if (tag >= XBOX_VR_TAG_GUN_RIGHT && tag <= XBOX_VR_TAG_GUN_LEFT_PART) {
        VrM4 gm = gun_matrix(tag == XBOX_VR_TAG_GUN_LEFT || tag == XBOX_VR_TAG_GUN_LEFT_PART ? 0 : 1);
        d = m4_mul(&d, &gm);
    }
    for (g = 0; g < groups; g++) {
        if (!(group_mask & (1u << g)))
            continue;
        m4_from_rows(&m, in + off + g * 16);
        r = m4_mul(&d, &m);
        m4_to_rows(&r, out + off + g * 16);
    }
}

/* ── single pass: the eyes in the title's own frame ───────────────────────
 *
 * With multiview every draw reaches both eyes at once, and its vertex stage
 * carries the clip position the title's transform made into each eye's
 * (src/d3d/d3d8_vr_eyes.h): clip_eye = K_eye * clip. For a draw through the
 * title's projection P,
 *
 *   K_eye = P'_eye * delta_eye * [G] * P^-1
 *
 * undoes P back to the camera's view space, moves that into the eye (and,
 * for the gun, from where the title put it onto the hand), and projects it
 * through the eye's lens. The same as the replay's registers, for any draw
 * whatever it does before its projection (skinned pieces too), since every
 * draw's position passes through P last. */

/* The near plane of a projection's rows (z = P22 z + P23, w = z: the plane
 * where z_clip = 0 is at -P23 / P22). A distance. */
static double proj_near(const float *p)
{
    return p[10] != 0.0f ? fabs((double)p[11] / p[10]) : 0.0;
}

static void note_near(double z)
{
    int k;

    for (k = 0; k < S.n_nears; k++)
        if (fabs(S.nears[k] - z) <= z * 0.01)
            break;
    if (k == S.n_nears) {
        if (S.n_nears == 8)
            return;
        S.nears[k] = z;
        S.near_count[k] = 0;
        S.n_nears++;
    }
    S.near_count[k]++;
}

/* A projection through the world's near plane, by its x and y scales:
 * counted this frame, and whether it is the world's -- last frame's
 * commonest, or this frame's so far (a scope zooming changes the world's
 * own from one frame to the next). */
static int note_scale(float sx, float sy)
{
    int k, most = 0, j;

    for (k = 0; k < S.n_scales; k++)
        if (fabsf(S.scales[k][0] - sx) <= sx * 0.01f && fabsf(S.scales[k][1] - sy) <= sy * 0.01f)
            break;
    if (k == S.n_scales) {
        if (S.n_scales == 8)
            return 1;                   /* not counted: taken, as before */
        S.scales[k][0] = sx;
        S.scales[k][1] = sy;
        S.scale_count[k] = 0;
        S.n_scales++;
    }
    S.scale_count[k]++;
    if (S.world_scale[1] <= 0.0f ||
        (fabsf(S.world_scale[0] - sx) <= sx * 0.01f && fabsf(S.world_scale[1] - sy) <= sy * 0.01f))
        return 1;
    for (j = 0; j < S.n_scales; j++)
        if (S.scale_count[j] > most)
            most = S.scale_count[j];
    return S.scale_count[k] >= most;
}

static int few_last_frame(double z)
{
    int k;

    for (k = 0; k < S.last_n; k++)
        if (fabs(S.last_nears[k] - z) <= z * 0.01)
            return S.last_count[k] * 4 <= S.last_total;
    return 0;                           /* not seen last frame: not judged yet */
}

static int eyes_on(void)
{
    return S.active && S.single_pass && S.multiview_ok && S.mode == XBOX_VR_MODE_STEREO &&
           S.v.valid;
}

/* The world's matrices kept from one draw to the next (eye_k_3d, no gun).
 *
 * A frame's world is drawn through one projection, or two or three, and
 * every draw worked the same matrices out again: an inverse, three poses
 * and six products in doubles, 0.2 ms of a 12.6 ms frame on a Quest 3
 * (a profile of 266 draws). Everything that sum reads is
 * gathered into an EyeKIn first, and the answer to the same EyeKIn as one
 * of the last four is that one's -- with the view space's handedness, which
 * the sum also sets (eye_projection). Compared as bytes, so the struct is
 * zeroed before it is filled.
 *
 * RECOMP_VR_EYE_MEMO=0: each draw's worked out, as before; =check: worked
 * out as before and compared with what was kept (vr_core_eye_memo_stats). */
typedef struct {
    float  p[16];           /* the title's projection */
    double tan[8];          /* each eye's tangents: left, right, up, down */
    double scope_t, scope_fraction, upm;
    VrPose cam, eye[2], scope_cam;
    int    scope;           /* the scope's view is drawn too */
} EyeKIn;

enum { EYE_MEMOS = 4 };
static struct {
    EyeKIn in;
    float  out[48];
    int    flip_z, valid;
} g_eye_memo[EYE_MEMOS];
static int g_eye_memo_next;
static unsigned long g_eye_memo_asked, g_eye_memo_kept, g_eye_memo_wrong;

static int g_eye_memo_mode = -1;

static int eye_memo_mode(void)
{
    if (g_eye_memo_mode < 0) {
        const char *v = getenv("RECOMP_VR_EYE_MEMO");
        g_eye_memo_mode = v && v[0] == '0' ? 0 : v && strcmp(v, "check") == 0 ? 2 : 1;
    }
    return g_eye_memo_mode;
}

/* For its test (tests/vr_eye_memo): 0 off, 1 on, 2 check. */
void vr_core_eye_memo_set(int mode) { g_eye_memo_mode = mode; }

/* What eye_k_3d reads for a draw that is no gun's: nothing else. */
static void eye_k_in(const float *p_rows, EyeKIn *in)
{
    int e;

    memset(in, 0, sizeof *in);
    memcpy(in->p, p_rows, sizeof in->p);
    for (e = 0; e < 2; e++) {
        in->tan[e * 4 + 0] = S.v.tan_l[e];
        in->tan[e * 4 + 1] = S.v.tan_r[e];
        in->tan[e * 4 + 2] = S.v.tan_u[e];
        in->tan[e * 4 + 3] = S.v.tan_d[e];
        in->eye[e] = S.v.eye[e];
    }
    in->upm = S.upm;
    in->cam = S.cam;
    in->scope = S.scope_vis && S.sight != XBOX_VR_SIGHT_DOT;
    if (in->scope) {
        in->scope_t = S.scope_t;
        in->scope_fraction = vr_core_scope_rect();
        in->scope_cam = S.scope_cam;
    }
}

void vr_core_eye_memo_stats(unsigned long *asked, unsigned long *kept, unsigned long *wrong)
{
    if (asked) *asked = g_eye_memo_asked;
    if (kept)  *kept = g_eye_memo_kept;
    if (wrong) *wrong = g_eye_memo_wrong;
}

static int eye_k_3d_sum(const float *p_rows, int hand, float out[48]);

static int eye_k_3d(const float *p_rows, int hand, float out[48])
{
    int mode = hand < 0 ? eye_memo_mode() : 0, i, at, ok;
    EyeKIn in;

    if (!mode)
        return eye_k_3d_sum(p_rows, hand, out);
    eye_k_in(p_rows, &in);
    g_eye_memo_asked++;
    {
        static double said;
        if (S.now >= said) {
            if (said > 0.0)
                fprintf(stderr, "[VR] the eyes' matrices: %lu world draws, %lu of them through a "
                        "projection and a view worked out already%s\n", g_eye_memo_asked,
                        g_eye_memo_kept, g_eye_memo_wrong ? " (CHECK: some kept ones were wrong)" : "");
            said = S.now + 30.0;
        }
    }
    for (i = 0; i < EYE_MEMOS; i++)
        if (g_eye_memo[i].valid && memcmp(&g_eye_memo[i].in, &in, sizeof in) == 0)
            break;
    if (i < EYE_MEMOS) {
        g_eye_memo_kept++;
        if (mode == 2) {
            /* Worked out all the same, and the two compared. */
            ok = eye_k_3d_sum(p_rows, hand, out);
            if (!ok || memcmp(out, g_eye_memo[i].out, sizeof g_eye_memo[i].out) != 0 ||
                S.flip_z != g_eye_memo[i].flip_z) {
                if (g_eye_memo_wrong++ < 8)
                    fprintf(stderr, "[VR] the eyes' matrices: a kept one differs from the one worked "
                            "out (RECOMP_VR_EYE_MEMO=check; handedness %d then %d)\n",
                            g_eye_memo[i].flip_z, S.flip_z);
            }
            return ok;
        }
        memcpy(out, g_eye_memo[i].out, sizeof g_eye_memo[i].out);
        S.flip_z = g_eye_memo[i].flip_z;
        return 1;
    }
    at = g_eye_memo_next;
    g_eye_memo_next = (g_eye_memo_next + 1) % EYE_MEMOS;
    g_eye_memo[at].valid = 0;
    ok = eye_k_3d_sum(p_rows, hand, out);
    if (ok) {
        memcpy(&g_eye_memo[at].in, &in, sizeof in);     /* its padding too: compared as bytes */
        memcpy(g_eye_memo[at].out, out, sizeof g_eye_memo[at].out);
        g_eye_memo[at].flip_z = S.flip_z;
        g_eye_memo[at].valid = 1;
    }
    return ok;
}

static int eye_k_3d_sum(const float *p_rows, int hand, float out[48])
{
    VrM4 P, Pi, Pe, D, K;
    float pe[16];
    int e;

    m4_from_rows(&P, p_rows);
    if (!m4_inverse(&P, &Pi))
        return 0;
    for (e = 0; e < 3; e++) {
        if (e == 2 && (!S.scope_vis || hand >= 0 || S.sight == XBOX_VR_SIGHT_DOT)) {
            /* No scope (a dot sight has no view), or the gun itself:
             * nothing in the scope's view. */
            memset(out + 32, 0, 16 * sizeof(float));
            continue;
        }
        eye_projection(e, p_rows, pe);      /* first: it says which way z points */
        m4_from_rows(&Pe, pe);
        D = eye_delta(e);
        if (hand >= 0) {
            VrM4 g = gun_matrix(hand);
            D = m4_mul(&D, &g);
        }
        K = m4_mul(&Pe, &D);
        K = m4_mul(&K, &Pi);
        m4_to_rows(&K, out + e * 16);
    }
    return 1;
}

/* The title's 2D screen on a plane fixed to the head: vr_hud_distance in
 * front, vr_hud_height tall, 4:3, seen by each eye from where it is. A 2D
 * draw's clip position is (x w, y w, z w, w) with x and y across the screen
 * (-1..1) and w 1, or 1/rhw for pre-transformed vertices; Q takes it to the
 * point on the plane in the head's view space, w times over, which is the
 * same point. Its depth keeps the title's own 2D z (row 2 below), so a HUD
 * that the title draws in front of its world still is. */
static int eye_k_hud(float out[48])
{
    double d = S.hud_dist > 0.05f ? S.hud_dist : 1.4;
    double hh = d * tan((S.hud_deg > 1.0f ? S.hud_deg : 40.0) * 0.5 * M_PI / 180.0);
    double hw = hh * 4.0 / 3.0, u = S.upm;
    VrM4 Q, Pe, M, K;
    float pe[16];
    int e, j;

    if (!S.have_ref)
        return 0;
    memset(&Q, 0, sizeof Q);
    Q.m[0][0] = hw * u;
    Q.m[1][1] = hh * u;
    Q.m[3][3] = 1.0;
    for (e = 0; e < 2; e++) {
        VrPose in_head = pose_mul(pose_inv(S.v.head), S.v.eye[e]);
        eye_projection(e, S.ref_proj, pe);
        Q.m[2][3] = (S.flip_z ? 1.0 : -1.0) * d * u;   /* forward, in the title's axes */
        m4_from_rows(&Pe, pe);
        M = m4_from_pose(pose_inv(in_head), u, S.flip_z);
        K = m4_mul(&Pe, &M);
        K = m4_mul(&K, &Q);
        /* z' = (the plane's middle's w) * z: z'/w' is the title's z/w
         * there, and within a few percent of it across the plane. */
        {
            double wc = K.m[3][3];
            for (j = 0; j < 4; j++)
                K.m[2][j] = j == 2 ? wc : 0.0;
        }
        m4_to_rows(&K, out + e * 16);
    }
    return 1;
}

void vr_core_set_sprite_mid(float x, float y)
{
    S.sprite_mid[0] = x;
    S.sprite_mid[1] = y;
}

void vr_core_set_sprite_z(double z)
{
    S.sprite_z = z;
    S.sprite_box_set = 0;               /* until the box, which follows */
}

void vr_core_set_sprite_box(float x0, float y0, float x1, float y1, double z0, double z1)
{
    S.sprite_box[0] = x0;
    S.sprite_box[1] = y0;
    S.sprite_box[2] = x1;
    S.sprite_box[3] = y1;
    S.sprite_box[4] = z0;
    S.sprite_box[5] = z1;
    S.sprite_box_set = 1;
}

/* A point on the title's screen (x, y -1..1, z its clip z / w) back through
 * the world's projection's inverse, into the title's camera space. */
static int sprite_unproject(const VrM4 *Pi, double x, double y, double z, double out[3])
{
    double c[4], p[4];
    int r;

    c[0] = x; c[1] = y; c[2] = z; c[3] = 1.0;
    for (r = 0; r < 4; r++)
        p[r] = Pi->m[r][0] * c[0] + Pi->m[r][1] * c[1] + Pi->m[r][2] * c[2] + Pi->m[r][3] * c[3];
    if (fabs(p[3]) < 1e-9)
        return 0;
    out[0] = p[0] / p[3];
    out[1] = p[1] / p[3];
    out[2] = p[2] / p[3];
    return 1;
}

/* The hand whose gun's muzzle (as the title has it, in its camera's space)
 * the next 2D sprite sits at, or -1: its middle and depth back through the
 * world's projection, within a quarter of a unit (a metre for TimeSplitters
 * 2) of the muzzle the title reported (xbox_vr_set_scope_muzzle), mirrored
 * across for the second of a pair -- and every corner of its batch's box
 * (its extent on the screen at its nearest and farthest depths) within half
 * a metre. At first the middle alone was tested, and a batch of flames
 * walked up to passed: one sprite a step from the eye and the rest metres
 * off put the box's middle (in screen and in z/w, which crowds the
 * distance towards the eye) beside the muzzle, and the whole fire went
 * with the gun, following the hand (up close to burning debris, the flames
 * moved with the view and hung by the rifle's scope).
 *
 * A batch all at one depth (its nearest and farthest depths within 10 cm
 * of each other) is a flash, however wide: within a metre. The plasma
 * guns' flashes reach 0.51-0.61 m from the muzzle, all at one depth, and
 * at half a metre they were left in the world, hanging where the game's
 * own gun is, off to the side of the view. A fire is spread in depth (the
 * debris: 0.71 to 0.98 in z / w, metres apart).
 *
 * A sprite nearer the muzzle of the gun in the hand (the title's muzzle
 * through the gun's matrix) than the title's own muzzle is left in the
 * world: the title has started it at the gun in the hand already, and the
 * two muzzles can be within a quarter of a metre of each other when the
 * hand is held out where the title's gun is drawn.
 *
 * Sprites the title draws as the world's (xbox_vr_set_world_sprites) are
 * not tested at all. A test of where a sprite is cannot tell a particle the
 * title started at the gun in the hand once it has drifted off: the plasma
 * autorifle's steam rises from the barrel in the hand, and the puffs that
 * drifted nearer the title's muzzle than the hand's were moved with the
 * gun as well, as far again, and drawn nearer the eye than the barrel. */
static int muzzle_sprite_hand(void)
{
    VrM4 P, Pi;
    double p[3], deep = 0.0;
    int gun = S.left_handed ? 0 : 1, h;

    if (!S.muzzle_set || S.mode != XBOX_VR_MODE_STEREO)
        return -1;
    m4_from_rows(&P, S.ref_proj);
    if (!m4_inverse(&P, &Pi))
        return -1;
    if (!sprite_unproject(&Pi, S.sprite_mid[0], S.sprite_mid[1], S.sprite_z, p))
        return -1;
    if (S.sprite_box_set) {
        /* How deep the batch is: its middle at its nearest and its
         * farthest depth (one that will not unproject is as deep as can
         * be). */
        double a[3], b[3];
        if (sprite_unproject(&Pi, S.sprite_mid[0], S.sprite_mid[1], S.sprite_box[4], a) &&
            sprite_unproject(&Pi, S.sprite_mid[0], S.sprite_mid[1], S.sprite_box[5], b))
            deep = sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) +
                        (a[2] - b[2]) * (a[2] - b[2]));
        else
            deep = 1e30;
    }
    for (h = 0; h < 2; h++) {
        double m[3], dx, dy, dz, far = 0.0, upm = S.upm > 0.0 ? S.upm : 1.0;
        double reach = deep < 0.1 * upm ? 1.0 : 0.5;     /* metres: a flash, or a batch in depth */
        int k;
        if (h != gun && !S.two_guns_prev)
            continue;
        m[0] = h == gun ? S.muzzle[0] : -S.muzzle[0];
        m[1] = S.muzzle[1];
        m[2] = S.muzzle[2];
        dx = p[0] - m[0]; dy = p[1] - m[1]; dz = p[2] - m[2];
        if (dx * dx + dy * dy + dz * dz >= 0.25 * 0.25 * S.upm * S.upm)
            continue;
        if (S.v.hand_valid[h]) {
            /* Nearer the muzzle of the gun in the hand than the title's
             * own: a sprite the title started at the gun in the hand
             * already (TimeSplitters 2's guns' charge and steam, through
             * xbox_vr_gun_point), which is in the world where it belongs.
             * Moved with the gun as well, it would go as far again. */
            VrM4 g = gun_matrix(h);
            double a[3], e2 = 0.0, m2 = dx * dx + dy * dy + dz * dz;
            for (k = 0; k < 3; k++) {
                a[k] = g.m[k][0] * m[0] + g.m[k][1] * m[1] + g.m[k][2] * m[2] + g.m[k][3];
                e2 += (p[k] - a[k]) * (p[k] - a[k]);
            }
            if (e2 < m2) {
                if (S.muzzle_hand_left++ < 6 || S.muzzle_hand_left % 500 == 0)
                    fprintf(stderr, "[VR] sprites at the muzzle of the gun in the %s hand left in the "
                            "world: they are %.2f m from it, %.2f m from the title's (%lu)\n",
                            h ? "right" : "left", sqrt(e2) / upm, sqrt(m2) / upm, S.muzzle_hand_left);
                continue;
            }
        }
        /* The farthest corner of the batch's box from the muzzle, in the
         * title's units (a corner that will not unproject is as far as can
         * be). Logged in metres either way, so a headset's log says how
         * much room a real flash has. */
        for (k = 0; k < 8 && S.sprite_box_set; k++) {
            double q[3], d;
            if (!sprite_unproject(&Pi, S.sprite_box[k & 1 ? 2 : 0], S.sprite_box[k & 2 ? 3 : 1],
                                  S.sprite_box[k & 4 ? 5 : 4], q)) {
                far = 1e30;
                break;
            }
            dx = q[0] - m[0]; dy = q[1] - m[1]; dz = q[2] - m[2];
            d = sqrt(dx * dx + dy * dy + dz * dz);
            if (d > far)
                far = d;
        }
        if (far >= reach * S.upm) {
            /* Its middle at the muzzle, its batch spread far past it: a
             * batch of the world's (the first 6, then one in 500). */
            if (S.muzzle_spread++ < 6 || S.muzzle_spread % 500 == 0)
                fprintf(stderr, "[VR] sprites whose middle is at the gun's muzzle left in the world: "
                        "their batch reaches %.2f m from it, %.2f m deep (%lu; box x %.2f..%.2f "
                        "y %.2f..%.2f z %.4f..%.4f)\n", far / upm, deep / upm, S.muzzle_spread,
                        S.sprite_box[0], S.sprite_box[2], S.sprite_box[1], S.sprite_box[3],
                        S.sprite_box[4], S.sprite_box[5]);
            continue;
        }
        if (S.muzzle_hits++ < 6 || S.muzzle_hits % 500 == 0) {
            if (S.sprite_box_set)
                fprintf(stderr, "[VR] sprites at the gun's muzzle go with the %s gun, all of them "
                        "within %.2f m of it, %.2f m deep (%lu)\n", h ? "right" : "left", far / upm,
                        deep / upm, S.muzzle_hits);
            else
                fprintf(stderr, "[VR] sprites at the gun's muzzle go with the %s gun, by their "
                        "middle alone: no box given (%lu)\n", h ? "right" : "left", S.muzzle_hits);
        }
        return h;
    }
    return -1;
}

/* A gun's sprite that the title says belongs at that gun's muzzle
 * (xbox_vr_set_gun_sprites_at_muzzle): the eyes' matrices that put its
 * middle there, whatever depth it was drawn at, and take it onto the hand
 * as the gun goes. Its corners keep the size they have on the title's
 * screen, at the muzzle's distance from the title's camera.
 *
 * Its own depth is not used (Z: every vertex at the muzzle's depth on the
 * screen). The sprite a gun is drawn with need not be depth-tested at the
 * world's depths; one that was not was not taken for the gun's at all,
 * and was left on the HUD's plane or flat on the view, following the head
 * at the place on the screen where the title's own gun would have it. In
 * the headset, the Lasergun's glow hung there, apart from the gun in the
 * hand and from the world, whichever way either moved.
 *
 * Then its middle is moved onto the muzzle (C), so that a sprite placed
 * a little off it on the screen (or one drawn while the muzzle known here
 * is a weapon behind) still starts at the gun in the hand. */
static int eye_k_gun_sprite(int hand, float out[48])
{
    static unsigned long said;
    VrM4 P, Pi, Pe, D, G, K, C, Z;
    double m[3], c[3], clip[4], zm, off;
    float pe[16];
    int gun = S.left_handed ? 0 : 1, e, r;

    if (!S.have_ref || !S.muzzle_set || S.mode != XBOX_VR_MODE_STEREO || !S.v.hand_valid[hand])
        return 0;
    m4_from_rows(&P, S.ref_proj);
    if (!m4_inverse(&P, &Pi))
        return 0;
    m[0] = hand == gun ? S.muzzle[0] : -S.muzzle[0];
    m[1] = S.muzzle[1];
    m[2] = S.muzzle[2];
    for (r = 0; r < 4; r++)
        clip[r] = P.m[r][0] * m[0] + P.m[r][1] * m[1] + P.m[r][2] * m[2] + P.m[r][3];
    if (fabs(clip[3]) < 1e-9)
        return 0;
    zm = clip[2] / clip[3];
    if (!sprite_unproject(&Pi, S.sprite_mid[0], S.sprite_mid[1], zm, c))
        return 0;
    off = sqrt((m[0] - c[0]) * (m[0] - c[0]) + (m[1] - c[1]) * (m[1] - c[1]) + (m[2] - c[2]) * (m[2] - c[2]));
    if (said++ < 6 || said % 600 == 0)
        fprintf(stderr, "[VR] a gun's sprite put at its muzzle (%s hand): its middle was %.2f m off it "
                "on the title's screen, at the muzzle's depth (%lu)\n", hand ? "right" : "left",
                off / (S.upm > 0.0 ? S.upm : 1.0), said);
    Z = m4_ident();
    Z.m[2][2] = 0.0;                    /* z' = the muzzle's z, times w */
    Z.m[2][3] = zm;
    C = m4_translate(m[0] - c[0], m[1] - c[1], m[2] - c[2]);
    for (e = 0; e < 3; e++) {
        if (e == 2) {
            memset(out + 32, 0, 16 * sizeof(float));     /* the gun itself: nothing in the scope's view */
            continue;
        }
        eye_projection(e, S.ref_proj, pe);  /* first: it says which way z points */
        m4_from_rows(&Pe, pe);
        D = eye_delta(e);
        G = gun_matrix(hand);
        D = m4_mul(&D, &G);
        K = m4_mul(&Pe, &D);
        K = m4_mul(&K, &C);
        K = m4_mul(&K, &Pi);
        K = m4_mul(&K, &Z);
        m4_to_rows(&K, out + e * 16);
    }
    return 1;
}

/* The world's projection's depth rows (z and w, as column-vector rows) and
 * the title's units a metre: with them an eye's depth (eye_projection keeps
 * the title's depth rows) is turned back into a distance in front of that
 * eye. 0 until a 3D draw has given the world's projection. */
/* A projection's depth as a + b / w (w the clip w: the distance in front
 * of the eye, whichever way the title's z points), from its z and w rows:
 * z = a w + b for every point of a perspective projection. 0 if the rows
 * are not one. As d3d8_lights.c's eye_setup. */
static int depth_ab(const float *z_row, const float *w_row, float ab[2])
{
    int k, big = 0;

    for (k = 1; k < 3; k++)
        if (fabsf(w_row[k]) > fabsf(w_row[big]))
            big = k;
    if (fabsf(w_row[big]) < 1e-12f)
        return 0;
    ab[0] = z_row[big] / w_row[big];
    ab[1] = z_row[3] - ab[0] * w_row[3];
    return 1;
}

/* The beam's depth test. It solved d for the view's z and kept only a
 * positive one, as for a title whose w is +z: TimeSplitters 2's w is -z,
 * every distance came back negative, and the test hid nothing at all --
 * not the gun, not a wall. Now by the clip w, which is the distance
 * whichever way; and with the gun's own mapping for the depths in its
 * slice. vr_laser_depth 0: no test; 1: the world's mapping only. */
int vr_core_beam_depth(VrBeamDepth *out)
{
    static int said;
    double upm = S.upm > 0.0 ? S.upm : 1.0;
    int hand = S.left_handed ? 0 : 1, g = -1;

    if (!S.have_ref || S.laser_depth <= 0 || !depth_ab(S.ref_proj + 8, S.ref_proj + 12, out->world_ab))
        return 0;
    out->units_a_metre = (float)upm;
    out->bias_world = (float)(S.laser_bias * upm);
    out->bias_gun = (float)(S.laser_gun_bias * upm);
    out->gun_below = -1.0f;
    out->gun_floor = 0.0f;
    if (S.gun_zw_set[hand])
        g = hand;
    else if (S.gun_zw_set[!hand])
        g = !hand;
    if (S.laser_depth >= 2 && g >= 0 && depth_ab(S.gun_zw[g], S.gun_zw[g] + 4, out->gun_ab) &&
        out->world_ab[1] < 0.0f && out->gun_ab[1] < 0.0f) {
        /* The gun's slice is in front of the world's when every depth the
         * gun writes (up to a_g, its depth at any distance) is under the
         * world's at its own near plane (where its d is 0). */
        double world_near = -(double)out->world_ab[1] / out->world_ab[0];
        double world_at_near = out->world_ab[0] + out->world_ab[1] / (world_near * 1.02);
        if (fabsf(out->gun_ab[0] - out->world_ab[0]) > 1e-6f && out->gun_ab[0] <= world_at_near) {
            out->gun_below = out->gun_ab[0];
            /* Nothing of the gun is nearer the eye than 8 cm (its near
             * plane is 6.4 cm in TimeSplitters 2); the HUD's plane, drawn at
             * depth 0.001, would read as the gun at 7 cm. */
            {
                /* ... and past the gun's own clip plane, which (as the
                 * HUD's depth read back) is in the title's units whatever
                 * the world's scale (TS2: 0.064 and 0.072). */
                double gun_near = out->gun_ab[0] > 0.0f ? -(double)out->gun_ab[1] / out->gun_ab[0] : 0.0;
                double f = 0.08 * upm;
                out->gun_floor = (float)(f > 1.25 * gun_near ? f : 1.25 * gun_near);
            }
        }
    }
    if (!said++)
        fprintf(stderr, "[VR] laser depth: world d = %.7g + %.7g/w, gun %s%.7g + %.7g/w, gun pixels "
                "below %.7g\n", (double)out->world_ab[0], (double)out->world_ab[1],
                out->gun_below < 0.0f ? "(not used) " : "", (double)out->gun_ab[0],
                (double)out->gun_ab[1], (double)out->gun_below);
    return 1;
}

/* ── crouching by crouching (the GENERAL page's CROUCH BY CROUCHING) ──
 *
 * The head lower than standing by the CROUCH DEPTH: the title presses its
 * own crouch (xbox_vr_head_crouched), and while that crouch lowers its eye
 * it says how far (xbox_vr_set_camera_lift), so the view is the head's
 * alone. Standing is the head's height at the last recentre, raised when
 * the head is seen 4 cm above it for a second (a recentre made bent, or
 * before the headset was on); never lowered by itself, which would end a
 * long crouch. Seated, turn it off, or recentre seated. */
static void crouch_say(const char *what, double drop)
{
    fprintf(stderr, "[VR] crouch by head: %s, %.2f m below standing (depth %.2f)\n", what, drop,
            S.crouch_depth);
}

static void crouch_update(void)
{
    double drop, now = S.now;

    if (!S.crouch_head || !S.active || !S.v.valid || !S.stand_set) {
        if (S.crouch_on)
            crouch_say("up (off or untracked)", 0.0);
        S.crouch_on = 0;
        S.crouch_t = S.stand_t = -1.0;
        return;
    }
    if (S.menu_open)
        return;                         /* as it was, while the menu is open */
    drop = S.stand_y - S.v.head.p.y;
    if (drop < -0.04) {
        if (S.stand_t < 0.0)
            S.stand_t = now;
        else if (now - S.stand_t >= 1.0) {
            S.stand_y = S.v.head.p.y;
            S.stand_t = -1.0;
            fprintf(stderr, "[VR] crouch by head: standing is higher, %.2f m\n", S.stand_y);
        }
    } else
        S.stand_t = -1.0;
    if (!S.crouch_on) {
        if (drop > S.crouch_depth) {
            if (S.crouch_t < 0.0)
                S.crouch_t = now;
            else if (now - S.crouch_t >= 0.12) {
                S.crouch_on = 1;
                crouch_say("down", drop);
            }
        } else
            S.crouch_t = -1.0;
    } else if (drop < S.crouch_depth - 0.08) {
        S.crouch_on = 0;
        S.crouch_t = -1.0;
        crouch_say("up", drop);
    }
}

int xbox_vr_head_crouched(void)
{
    read_settings();
    return S.crouch_on;
}

float xbox_vr_head_drop(void)
{
    return S.stand_set && S.v.valid ? (float)(S.stand_y - S.v.head.p.y) : 0.0f;
}

void xbox_vr_set_camera_lift(float title_units)
{
    double upm = S.upm > 0.0 ? S.upm : 1.0, m = (double)title_units / upm;

    m = m < 0.0 ? 0.0 : m > 1.0 ? 1.0 : m;
    if (fabs(m - S.cam_lift) < 1e-6)
        return;
    /* The camera is the eyes' and the title's (xbox_vr_head_angles feeds
     * it): changed with the device thread idle. */
    xbox_D3D8DeviceSync("the camera lifted");
    S.cam_lift = m;
    update_camera();
}

/* ── the title's HUD counter on a gun (AMMO ON GUN) ──
 *
 * The title draws its own counter as it always does, in its screen's
 * corner; its 2D draws under XBOX_D3D8_2D_GUN_* are put on a plane at that
 * gun instead of the HUD's: the corner point the title names goes to a
 * point beside the gun (xbox_vr_set_gun_hud), its screen at vr_gun_ammo_mm
 * millimetres a pixel around it, facing the head and rolled with the gun.
 * Built from this frame's head and hands, as the gun itself is drawn, so
 * the two move as one. */
int xbox_vr_gun_hud_wanted(void)
{
    read_settings();
    return S.gun_ammo && eyes_on();
}

void vr_core_set_gun_hud_screen(float w, float h)
{
    if (w > 0.0f && h > 0.0f) {
        S.gun_hud_screen[0] = w;
        S.gun_hud_screen[1] = h;
    }
}

/* Where the gun HUD's plane is in the room: its point for the title's
 * named pixel, right and up facing the head. 0 when it cannot be placed. */
static int gun_hud_frame(int hand, VrV3 *c, VrV3 *r, VrV3 *u)
{
    float in[3], g[3];
    double s = S.flip_z ? -1.0 : 1.0, upm = S.upm > 0.0 ? S.upm : 1.0, len;
    VrV3 to_head, up;

    if (hand < 0 || hand > 1 || !S.gun_hud[hand].set || !S.v.valid || !S.v.hand_valid[hand])
        return 0;
    in[0] = S.gun_hud[hand].at[0];
    in[1] = S.gun_hud[hand].at[1];
    in[2] = S.gun_hud[hand].at[2];
    if (!xbox_vr_gun_point(hand, in, g))
        return 0;
    *c = pose_apply(S.cam, v3(g[0] / upm, g[1] / upm, g[2] / upm * s));
    to_head = v3_sub(S.v.head.p, *c);
    len = v3_len(to_head);
    /* Up at the eye (a scope): back to the HUD, off a little further out
     * than it comes back, so it does not flicker at the line. */
    if (len < (S.gun_hud[hand].shown ? 0.12 : 0.15))
        return 0;
    to_head = v3_scale(to_head, 1.0 / len);
    up = q_rotate(S.v.aim[hand].q, v3(0, 1, 0));
    up = v3_sub(up, v3_scale(to_head, v3_dot(up, to_head)));
    if (v3_len(up) < 0.17)
        up = q_rotate(S.v.head.q, v3(0, 1, 0));
    up = v3_sub(up, v3_scale(to_head, v3_dot(up, to_head)));
    if (v3_len(up) < 1e-6)
        return 0;
    *u = v3_norm(up);
    *r = v3_norm(v3_cross(*u, to_head));
    return 1;
}

int xbox_vr_set_gun_hud(int hand, float x, float y, const float at[3])
{
    VrV3 c, r, u;
    int ok;

    read_settings();
    if (hand < 0 || hand > 1 || !at)
        return 0;
    /* Its answer reads what the gun's draws before it left (the anchor). */
    xbox_D3D8DeviceSync("the gun's HUD");
    S.gun_hud[hand].x = x;
    S.gun_hud[hand].y = y;
    S.gun_hud[hand].at[0] = at[0];
    S.gun_hud[hand].at[1] = at[1];
    S.gun_hud[hand].at[2] = at[2];
    S.gun_hud[hand].set = 1;
    ok = S.gun_ammo && eyes_on() && S.have_ref && S.anchor_fresh[hand] && !S.menu_open && !S.open &&
         gun_hud_frame(hand, &c, &r, &u);
    S.gun_hud[hand].shown = ok;
    return ok;
}

/* A 2D draw's clip position (x w, y w, z w, w; x and y -1..1 across the
 * title's screen) to each eye's clip: the screen's pixels as points on a
 * plane in the room (c the point for the title's named pixel (ax, ay), r
 * and u its right and up, sc metres a pixel; Q, in the title's units, the
 * room's frame), then the eye's view and projection. Depth as the HUD
 * plane's: the title's own 2D z, taken at the named point. */
static int eye_k_plane(VrV3 c, VrV3 r, VrV3 u, double ax, double ay, double sc, float out[48])
{
    double W = S.gun_hud_screen[0], H = S.gun_hud_screen[1];
    double upm = S.upm > 0.0 ? S.upm : 1.0;
    double fz, xa, ya;
    VrV3 o;
    VrM4 Q, Pe, M, K;
    float pe[16];
    int e, j;

    if (!S.have_ref || W <= 0.0 || H <= 0.0)
        return 0;
    eye_projection(0, S.ref_proj, pe);      /* first: it says which way z points */
    fz = S.flip_z ? -1.0 : 1.0;
    /* pixel (px, py) = ((x + 1) W / 2, (1 - y) H / 2) goes to
     * c + r sc (px - ax) + u sc (ay - py). */
    o = v3_add(c, v3_add(v3_scale(r, sc * (W * 0.5 - ax)), v3_scale(u, sc * (ay - H * 0.5))));
    memset(&Q, 0, sizeof Q);
    Q.m[0][0] = r.x * sc * W * 0.5 * upm;
    Q.m[1][0] = r.y * sc * W * 0.5 * upm;
    Q.m[2][0] = r.z * sc * W * 0.5 * upm * fz;
    Q.m[0][1] = u.x * sc * H * 0.5 * upm;
    Q.m[1][1] = u.y * sc * H * 0.5 * upm;
    Q.m[2][1] = u.z * sc * H * 0.5 * upm * fz;
    Q.m[0][3] = o.x * upm;
    Q.m[1][3] = o.y * upm;
    Q.m[2][3] = o.z * upm * fz;
    Q.m[3][3] = 1.0;
    xa = 2.0 * ax / W - 1.0;
    ya = 1.0 - 2.0 * ay / H;
    for (e = 0; e < 2; e++) {
        eye_projection(e, S.ref_proj, pe);
        m4_from_rows(&Pe, pe);
        M = m4_from_pose(pose_inv(S.v.eye[e]), upm, S.flip_z);
        K = m4_mul(&Pe, &M);
        K = m4_mul(&K, &Q);
        {
            double wa = K.m[3][0] * xa + K.m[3][1] * ya + K.m[3][3];
            for (j = 0; j < 4; j++)
                K.m[2][j] = j == 2 ? wa : 0.0;
        }
        m4_to_rows(&K, out + e * 16);
    }
    return 1;
}

static int eye_k_gun_hud(int hand, float out[48])
{
    VrV3 c, r, u;

    if (!gun_hud_frame(hand, &c, &r, &u))
        return 0;
    return eye_k_plane(c, r, u, S.gun_hud[hand].x, S.gun_hud[hand].y,
                       (S.gun_hud_mm > 0.05 ? S.gun_hud_mm : 0.5) / 1000.0, out);
}

/* ── the title's HUD on the wrist (WRIST HUD) ──
 *
 * On the off hand (the one without the gun; the left, or the right when
 * left-handed -- with a gun in each, still that one), a plate over the back
 * of the wrist: WRIST ALONG back along the arm from the controller's grip
 * (the aim pose's axis: the grip's -z is the axis through the curled
 * fingers, tilted well off the forearm), WRIST OUT off the wrist, upright
 * and facing the head, so the title's HUD reads as it does on its screen.
 * The grip's +x points right in either hand held straight (OpenXR): the
 * back of the left hand is -x, of the right +x. Raised to look
 * (wrist_update): the back of the wrist turned to the eyes and inside the
 * view; down again past wider limits, so it does not flicker.
 * Each slot can be put on a wrist of its own (its WRIST row; the Arcade
 * radar on the right wrist, say): the off hand's as above, or the left or
 * the right whichever holds the gun; each wrist is raised to look at on its
 * own. */
static int wrist_hand_of(int slot)
{
    int h = slot >= 0 && slot < XBOX_VR_WRIST_SLOTS ? S.wrist_hand[slot] : 0;

    if (h == 1)
        return XBOX_VR_HAND_LEFT;
    if (h == 2)
        return XBOX_VR_HAND_RIGHT;
    return S.left_handed ? XBOX_VR_HAND_RIGHT : XBOX_VR_HAND_LEFT;
}

static int wrist_frame(int off, VrV3 *c, VrV3 *r, VrV3 *u, double *facing, double *gaze, double *dist)
{
    double ds, len;
    VrPose g;
    VrV3 n, to_head, up, fwd;

    if (!S.v.valid || !S.v.hand_valid[off])
        return 0;
    g = S.v.grip[off];
    ds = (off == XBOX_VR_HAND_LEFT ? -1.0 : 1.0) * (S.wrist_side ? -1.0 : 1.0);
    n = q_rotate(g.q, v3(ds, 0, 0));
    *c = v3_add(v3_add(g.p, q_rotate(aim_untipped(off), v3(0, 0, S.wrist_along))), v3_scale(n, S.wrist_out));
    to_head = v3_sub(S.v.head.p, *c);
    len = v3_len(to_head);
    if (len < 0.08)
        return 0;
    to_head = v3_scale(to_head, 1.0 / len);
    fwd = q_rotate(S.v.head.q, v3(0, 0, -1));
    if (facing)
        *facing = v3_dot(n, to_head);
    if (gaze)
        *gaze = -v3_dot(fwd, to_head);
    if (dist)
        *dist = len;
    up = q_rotate(S.v.head.q, v3(0, 1, 0));
    up = v3_sub(up, v3_scale(to_head, v3_dot(up, to_head)));
    if (v3_len(up) < 1e-6)
        return 0;
    *u = v3_norm(up);
    *r = v3_norm(v3_cross(*u, to_head));
    return 1;
}

static void wrist_update(void)
{
    int h, s;

    for (h = 0; h < 2; h++) {
        double facing = 0.0, gaze = 0.0, dist = 0.0;
        VrV3 c, r, u;
        int was = S.wrist_raised[h], used = 0;

        for (s = 0; s < XBOX_VR_WRIST_SLOTS; s++)
            if (S.wrist_slot[s].on && wrist_hand_of(s) == h)
                used = 1;
        if (!S.wrist_mode || !used || !wrist_frame(h, &c, &r, &u, &facing, &gaze, &dist))
            S.wrist_raised[h] = 0;
        else if (S.wrist_mode == 2)
            S.wrist_raised[h] = 1;
        else if (!S.wrist_raised[h])
            S.wrist_raised[h] = facing > 0.5 && gaze > 0.64 && dist < 0.75 && dist > 0.12;
        else
            S.wrist_raised[h] = !(facing < 0.3 || gaze < 0.5 || dist > 0.85 || dist < 0.1);
        if (S.wrist_raised[h] != was)
            fprintf(stderr, "[VR] wrist HUD: the %s wrist %s (facing %.2f, in view %.2f, %.2f m)\n",
                    h == XBOX_VR_HAND_LEFT ? "left" : "right", S.wrist_raised[h] ? "raised" : "lowered",
                    facing, gaze, dist);
    }
}

void xbox_vr_wrist_slot(int slot, const char *label, float width_mm)
{
    if (slot < 0 || slot >= XBOX_VR_WRIST_SLOTS || !label)
        return;
    snprintf(S.wrist_slot[slot].label, sizeof S.wrist_slot[slot].label, "%s", label);
    S.wrist_slot[slot].mm = width_mm > 1.0f ? width_mm : 50.0f;
    S.wrist_slot[slot].on = 1;
}

int xbox_vr_wrist_hud_wanted(void)
{
    read_settings();
    return S.wrist_mode && eyes_on();
}

int xbox_vr_set_wrist_hud(int slot, float x, float y, float width_px)
{
    VrV3 c, r, u;
    int ok, hand;

    read_settings();
    if (slot < 0 || slot >= XBOX_VR_WRIST_SLOTS)
        return 0;
    xbox_D3D8DeviceSync("the wrist HUD");   /* as the gun's HUD: it answers */
    hand = wrist_hand_of(slot);
    S.wrist[slot].x = x;
    S.wrist[slot].y = y;
    S.wrist[slot].w = width_px > 1.0f ? width_px : 1.0f;
    S.wrist[slot].set = 1;
    if (!S.wrist_mode || !eyes_on()) {
        S.wrist[slot].shown = 0;
        return 0;
    }
    /* Its hand not tracked (put down, one controller): the title's own, as
     * before, whatever WHEN LOWERED says -- not gone altogether. */
    if (!S.v.hand_valid[hand]) {
        S.wrist[slot].shown = 0;
        return 0;
    }
    ok = S.wrist_raised[hand] && S.have_ref && !S.menu_open && !S.open &&
         wrist_frame(hand, &c, &r, &u, NULL, NULL, NULL);
    S.wrist[slot].shown = ok;
    return ok ? 1 : S.wrist_lowered ? 0 : -1;
}

static int eye_k_wrist_hud(int slot, float out[48])
{
    VrV3 c, r, u;
    double mm;

    if (slot < 0 || slot >= XBOX_VR_WRIST_SLOTS || !S.wrist[slot].set ||
        !wrist_frame(wrist_hand_of(slot), &c, &r, &u, NULL, NULL, NULL))
        return 0;
    mm = (S.wrist_slot[slot].on ? S.wrist_slot[slot].mm : 50.0) * S.wrist_scale[slot];
    return eye_k_plane(c, r, u, S.wrist[slot].x, S.wrist[slot].y, mm / 1000.0 / S.wrist[slot].w, out);
}

/* ── the HUD's own layer (HUD DRAWN) ──
 *
 * At 120 Hz the radar and HUD blurred and smeared. The title draws at 60
 * there and the runtime makes every other headset frame from the last
 * (SpaceWarp, or plain reprojection), and the HUD drawn into the eyes'
 * pictures went with them: turned as if far away, moved along the scene's
 * motion, and softened with the scene by dynamic resolution and foveation.
 * On a layer of its own the compositor places it afresh for every
 * headset frame at the display's own sharpness: the HUD ahead as a quad
 * fixed to the head (in the view's space), the ammo counters and the
 * wrist's pieces as quads in the room where their planes are, facing the
 * head, as the eyes had them (eye_k_hud, eye_k_plane). The device draws
 * each piece of the title's 2D into its part of one image (d3d8_device.c,
 * "the HUD's own layer"): the matrix here takes a draw's clip position (x
 * and y -1..1 across the title's screen) to its part's, and the viewport
 * puts that part in place. Where a piece is in the room is not drawn, only
 * shown (vr_core_hud_pieces, for the runtime's quads).
 *
 * Each part holds a stretch of the title's screen round its piece, at
 * about the headset's own sharpness or better where it is shown: ahead,
 * the whole screen at twice its pixels (640 x 480); on the wrist, 1.25
 * times the slot's width across and, for the first slot, half that down (a
 * ring round the screen's middle), the second square (a radar); on a gun,
 * 360 x 240 of the title's pixels from the corner its counter is laid out
 * from, inward and up (xbox_vr_set_gun_hud), as far again as the counter
 * reaches. Gaps between the parts keep the compositor's filter from one
 * reaching into the next. */
static const struct { int x, y, w, h; } k_hud_part[VR_HUD_PIECES] = {
    {    0,   0, 1280, 960 },       /* ahead */
    { 1296,   0,  512, 256 },       /* the wrist's first slot */
    { 1824,   0,  208, 208 },       /* the wrist's second */
    { 1296, 272,  448, 288 },       /* the left gun's counter */
    { 1296, 576,  448, 288 },       /* the right gun's */
};

int vr_core_hud_layer_wanted(void)
{
    read_settings();
    return S.hud_layer;
}

int vr_core_hud_layer_draw(int kind, float px_off, float k[16], float vp[4], int part[4])
{
    double W = S.gun_hud_screen[0], H = S.gun_hud_screen[1];
    double x0 = 0.0, y0 = 0.0, x1 = 1.0, y1 = 1.0, sc = 0.0, ax = 0.0, ay = 0.0, sx, sy;
    int piece, hand = -1, slot = -1;
    VrV3 c = v3(0, 0, 0), r = v3(1, 0, 0), u = v3(0, 1, 0);
    VrHudPiece *p;

    if (!S.hud_layer || !eyes_on() || !S.have_ref)
        return -1;
    switch (kind) {
    case VR_EYES_HUD:           piece = VR_HUD_PIECE_HEAD; break;
    case VR_EYES_GUN_HUD_LEFT:  piece = VR_HUD_PIECE_GUN_LEFT; hand = XBOX_VR_HAND_LEFT; break;
    case VR_EYES_GUN_HUD_RIGHT: piece = VR_HUD_PIECE_GUN_RIGHT; hand = XBOX_VR_HAND_RIGHT; break;
    case VR_EYES_WRIST_HUD_A:   piece = VR_HUD_PIECE_WRIST_A; slot = 0; break;
    case VR_EYES_WRIST_HUD_B:   piece = VR_HUD_PIECE_WRIST_B; slot = 1; break;
    default:                    return -1;
    }
    /* On the gun or the wrist; ahead if it cannot be put there now, as in
     * the eyes (vr_core_eye_clip). */
    if (hand >= 0) {
        if (W > 0.0 && H > 0.0 && gun_hud_frame(hand, &c, &r, &u)) {
            double cx = S.gun_hud[hand].x, cy = S.gun_hud[hand].y;
            ax = cx;
            ay = cy;
            sc = (S.gun_hud_mm > 0.05 ? S.gun_hud_mm : 0.5) / 1000.0;
            /* From a corner on the screen's right, the counter grows left. */
            x0 = cx > W * 0.5 ? cx - 320.0 : cx - 40.0;
            x1 = x0 + 360.0;
            y0 = cy - 176.0;
            y1 = cy + 64.0;
        } else
            piece = VR_HUD_PIECE_HEAD;
    } else if (slot >= 0) {
        if (W > 0.0 && H > 0.0 && S.wrist[slot].set &&
            wrist_frame(wrist_hand_of(slot), &c, &r, &u, NULL, NULL, NULL)) {
            double w = S.wrist[slot].w, hw = 0.625 * w;
            double hh = hw * k_hud_part[piece].h / k_hud_part[piece].w;
            ax = S.wrist[slot].x;
            ay = S.wrist[slot].y;
            sc = (S.wrist_slot[slot].on ? S.wrist_slot[slot].mm : 50.0) * S.wrist_scale[slot] / 1000.0 / w;
            x0 = ax - hw;
            x1 = ax + hw;
            y0 = ay - hh;
            y1 = ay + hh;
        } else
            piece = VR_HUD_PIECE_HEAD;
    }
    S.hud_draws++;
    p = &S.hud_piece[piece];
    part[0] = p->part[0] = k_hud_part[piece].x;
    part[1] = p->part[1] = k_hud_part[piece].y;
    part[2] = p->part[2] = k_hud_part[piece].w;
    part[3] = p->part[3] = k_hud_part[piece].h;
    memset(k, 0, 16 * sizeof(float));
    k[11] = 0.5f;                       /* depth: halfway, nothing tests it */
    k[15] = 1.0f;
    if (piece == VR_HUD_PIECE_HEAD) {
        /* The whole screen: as it is. A plane vr_hud_distance ahead,
         * vr_hud_height tall and 4:3, as eye_k_hud puts it. */
        double d = S.hud_dist > 0.05f ? S.hud_dist : 1.4;
        double hh = d * tan((S.hud_deg > 1.0f ? S.hud_deg : 40.0) * 0.5 * M_PI / 180.0);
        k[0] = 1.0f;
        k[5] = 1.0f;
        sx = W > 0.0 ? part[2] / W : 2.0;
        sy = H > 0.0 ? part[3] / H : 2.0;
        p->in_view = 1;
        p->pose = pose_ident();
        p->pose.p = v3(0, 0, -d);
        p->w = 2.0 * hh * 4.0 / 3.0;
        p->h = 2.0 * hh;
    } else {
        /* Its stretch of the screen to the whole part: x0..x1 to -1..1,
         * y0..y1 (down) to 1..-1. */
        double mx, my, xc0, xc1, yt, yb;
        xc0 = 2.0 * x0 / W - 1.0;
        xc1 = 2.0 * x1 / W - 1.0;
        yt = 1.0 - 2.0 * y0 / H;
        yb = 1.0 - 2.0 * y1 / H;
        k[0] = (float)(2.0 / (xc1 - xc0));
        k[3] = (float)(-(xc1 + xc0) / (xc1 - xc0));
        k[5] = (float)(2.0 / (yt - yb));
        k[7] = (float)(-(yt + yb) / (yt - yb));
        sx = part[2] / (x1 - x0);
        sy = part[3] / (y1 - y0);
        /* The quad: the pixel at the part's middle (the device's px_off
         * included) where eye_k_plane puts it, right and up as there, its
         * face to the head. */
        mx = 0.5 * (x0 + x1) - px_off;
        my = 0.5 * (y0 + y1) - px_off;
        p->in_view = 0;
        p->pose.p = v3_add(c, v3_add(v3_scale(r, sc * (mx - ax)), v3_scale(u, sc * (ay - my))));
        p->pose.q = q_from_axes(r, u, v3_cross(r, u));
        p->w = (x1 - x0) * sc;
        p->h = (y1 - y0) * sc;
    }
    vp[0] = (float)(part[0] + px_off * sx);
    vp[1] = (float)(part[1] + px_off * sy);
    vp[2] = (float)part[2];
    vp[3] = (float)part[3];
    S.hud_placed |= 1u << piece;
    return piece;
}

unsigned vr_core_hud_pieces(VrHudPiece out[])
{
    unsigned placed = S.hud_placed;

    memcpy(out, S.hud_piece, sizeof S.hud_piece);
    S.hud_placed = 0;
    return placed;
}

/* The laser follows the gun as the title moves it about the hand (a
 * reload's dip and its way back up, a draw, a shot's kick), as the gun's
 * model is drawn: the gun hand's root draw's model-view this frame against
 * the one where the title says the gun rests (xbox_vr_set_gun_rest), as one
 * move in the title's camera space, applied to the muzzle and a point ahead
 * of it before they go to the hand. Before, the beam left from the muzzle
 * where the gun rests along the controller's aim whatever the gun did, and
 * a reload left it pointing ahead of a gun turned down. A move of more than
 * half a metre is not one this knows: none. RECOMP_VR_LASER_FOLLOWS_GUN=0:
 * as before. */
static void set_gun_rest_run(const void *p)
{
    const VrSetArgs *a = (const VrSetArgs *)p;

    if (a->i[1] != S.gun_rest_weapon) {
        S.gun_rest_weapon = a->i[1];
        S.gun_rest_known[0] = S.gun_rest_known[1] = 0;
    }
    S.gun_rest_told = 1;
    S.gun_at_rest = a->i[0];
}

void xbox_vr_set_gun_rest(int at_rest, int weapon)
{
    VrSetArgs a;

    memset(&a, 0, sizeof a);
    a.i[0] = at_rest;
    a.i[1] = weapon;
    VR_DEVICE_RUN(set_gun_rest_run, a);
}

static int laser_follows_gun(void)
{
    static int on = -1;

    if (on < 0) {
        on = recomp_config_bool("RECOMP_VR_LASER_FOLLOWS_GUN", "vr_laser_follows_gun", 1);
        fprintf(stderr, "[VR] the laser follows the gun as the title moves it (a reload, a draw): %s "
                "(RECOMP_VR_LASER_FOLLOWS_GUN)\n", on ? "on" : "off");
    }
    return on;
}

/* One hand's move from where its gun rests, into copy `i`; 0 when there
 * is none to give. The title says when the gun hand's gun rests; a pair's
 * guns rest together (the second gun of a pair reloads with the first), so
 * each hand's rest is taken then from its own draw. */
static int gun_delta_hand(int hand, int i)
{
    VrM4 now, rest, inv, d;
    double u = S.upm > 0.0 ? S.upm : 1.0;
    int k;

    if (!S.anchored[hand])
        return 0;
    if (S.gun_at_rest) {
        memcpy(S.gun_rest_mv[hand], S.gun_mv[hand], sizeof S.gun_rest_mv[hand]);
        S.gun_rest_known[hand] = 1;
    }
    if (!S.gun_rest_known[hand])
        return 0;
    m4_from_rows(&now, S.gun_mv[hand]);
    m4_from_rows(&rest, S.gun_rest_mv[hand]);
    if (!m4_inverse(&rest, &inv))
        return 0;
    d = m4_mul(&now, &inv);
    if (!(d.m[0][3] * d.m[0][3] + d.m[1][3] * d.m[1][3] + d.m[2][3] * d.m[2][3] < 0.25 * u * u)) {
        static int said;
        if (said++ < 4)
            fprintf(stderr, "[VR] the %s gun moved %.2f m from where it rests: the laser not moved with it\n",
                    hand ? "right" : "left",
                    sqrt(d.m[0][3] * d.m[0][3] + d.m[1][3] * d.m[1][3] + d.m[2][3] * d.m[2][3]) / u);
        return 0;
    }
    for (k = 0; k < 16; k++)
        S.gun_delta[i][hand][k] = d.m[k / 4][k % 4];
    return 1;
}

/* At the end of a title frame, from its gun draws (vr_core_eye_clip): both
 * hands, so the second gun of a pair's beam follows its own gun. */
static void gun_delta_frame(void)
{
    int i = S.gun_delta_i ^ 1, ok[2] = { 0, 0 }, h;

    if (S.gun_rest_told)
        for (h = 0; h < 2; h++)
            ok[h] = gun_delta_hand(h, i);
    S.gun_delta_ok[0] = S.gun_delta_ok[1] = 0;
    S.gun_delta_i = i;
    S.gun_delta_ok[0] = ok[0];
    S.gun_delta_ok[1] = ok[1];
}

static void gun_delta_apply(const double *d, const float in[3], float out[3])
{
    int k;

    for (k = 0; k < 3; k++)
        out[k] = (float)(d[k * 4] * in[0] + d[k * 4 + 1] * in[1] + d[k * 4 + 2] * in[2] + d[k * 4 + 3]);
}

/* The laser sight: from the gun's muzzle along its aim, in the room's space
 * (metres), while it is on and a gun is held in stereo play. Beam 0 is the
 * gun hand's; beam 1 the off hand's, while it holds the second gun of a
 * pair (both hands' guns drawn last frame), from the muzzle mirrored
 * across as the title places that gun -- the muzzle flash's rule
 * (muzzle_sprite_hand). */
int vr_core_laser(int beam, VrV3 *from, VrV3 *to)
{
    int gun = S.left_handed ? 0 : 1, hand = beam ? gun ^ 1 : gun;
    VrV3 f, a;

    /* Only from the muzzle the title gave (xbox_vr_set_scope_muzzle): from
     * a guess it ran beside the gun or along its stock. */
    if (!S.laser || S.laser_barred || !S.active || S.mode != XBOX_VR_MODE_STEREO || S.menu_open || S.open ||
        S.title_menu || !S.v.valid || !S.v.hand_valid[hand] || !S.anchor_fresh_any || !S.muzzle_set ||
        (beam && !S.two_guns_prev))
        return 0;
    f = q_rotate(S.v.aim[hand].q, v3(0, 0, -1));
    a = v3_add(S.v.aim[hand].p, v3_scale(f, 0.45));
    if (S.muzzle_set) {
        float in[3], out[3];
        double s = S.flip_z ? -1.0 : 1.0, u = S.upm > 0.0 ? S.upm : 1.0;
        in[0] = beam ? -S.muzzle[0] : S.muzzle[0]; in[1] = S.muzzle[1]; in[2] = S.muzzle[2];
        if (xbox_vr_gun_point(hand, in, out))
            a = pose_apply(S.cam, v3(out[0] / u, out[1] / u, out[2] / u * s));
        /* Moved and turned as its own gun is (gun_delta_frame): the gun
         * hand's, or the second gun of a pair's. */
        if (S.gun_delta_ok[hand] && laser_follows_gun()) {
            double d[16];
            float ahead[3], p0[3], p1[3], o0[3], o1[3];
            memcpy(d, S.gun_delta[S.gun_delta_i][hand], sizeof d);
            ahead[0] = in[0];
            ahead[1] = in[1];
            ahead[2] = in[2] + (float)((S.flip_z ? 1.0 : -1.0) * u);   /* the camera's forward */
            gun_delta_apply(d, in, p0);
            gun_delta_apply(d, ahead, p1);
            if (xbox_vr_gun_point(hand, p0, o0) && xbox_vr_gun_point(hand, p1, o1)) {
                VrV3 a0 = pose_apply(S.cam, v3(o0[0] / u, o0[1] / u, o0[2] / u * s));
                VrV3 a1 = pose_apply(S.cam, v3(o1[0] / u, o1[1] / u, o1[2] / u * s));
                VrV3 dir = v3_sub(a1, a0);
                if (v3_len(dir) > 1e-6) {
                    a = a0;
                    f = v3_norm(dir);
                }
            }
        }
    }
    *from = a;
    *to = v3_add(a, v3_scale(f, 8.0));
    return 1;
}

static void set_glow_depth_run(const void *p)
{
    float units = *(const float *)p;

    S.glow_depth = units > 0.0f ? units : 0.0;
}

void xbox_vr_set_glow_depth(float units)
{
    VR_DEVICE_RUN(set_glow_depth_run, units);
}

static struct { int on; float x, y; } g_glow_mid;

static void set_glow_mid_run(const void *p)
{
    const VrSetArgs *a = (const VrSetArgs *)p;

    g_glow_mid.on = a->i[0];
    g_glow_mid.x = a->f[0];
    g_glow_mid.y = a->f[1];
}

void xbox_vr_set_glow_mid(int on, float x, float y)
{
    VrSetArgs a;

    memset(&a, 0, sizeof a);
    a.i[0] = on;
    a.f[0] = x;
    a.f[1] = y;
    VR_DEVICE_RUN(set_glow_mid_run, a);
}

#define GLOW_REG 64
static struct { float x, y, depth, shrink; } g_glow_reg[GLOW_REG];
static int g_glow_regn;

static void glow_register_run(const void *p)
{
    const VrSetArgs *a = (const VrSetArgs *)p;
    int index = a->i[0];

    if (index == 0)
        g_glow_regn = 0;
    if (index < 0 || index >= GLOW_REG)
        return;
    g_glow_reg[index].x = a->f[0];
    g_glow_reg[index].y = a->f[1];
    g_glow_reg[index].depth = a->f[2];
    g_glow_reg[index].shrink = a->f[3];
    if (index >= g_glow_regn)
        g_glow_regn = index + 1;
}

void xbox_vr_glow_register(int index, float x, float y, float depth, float shrink)
{
    VrSetArgs a;

    memset(&a, 0, sizeof a);
    a.i[0] = index;
    a.f[0] = x;
    a.f[1] = y;
    a.f[2] = depth;
    a.f[3] = shrink;
    VR_DEVICE_RUN(glow_register_run, a);
}

int xbox_vr_glow_find(float x, float y, float *depth, float *shrink)
{
    int i, best = -1;
    float bd = 4.0f;                    /* pixels, squared: within 2 */

    for (i = 0; i < g_glow_regn; i++) {
        float dx = g_glow_reg[i].x - x, dy = g_glow_reg[i].y - y, d = dx * dx + dy * dy;
        if (d < bd) {
            bd = d;
            best = i;
        }
    }
    if (best < 0)
        return 0;
    *depth = g_glow_reg[best].depth;
    *shrink = g_glow_reg[best].shrink;
    return 1;
}

int xbox_vr_glow_mid(float *x, float *y)
{
    if (!g_glow_mid.on)
        return 0;
    *x = g_glow_mid.x;
    *y = g_glow_mid.y;
    return 1;
}

static void set_sprite_scale_run(const void *p)
{
    float scale = *(const float *)p;

    S.sprite_scale = scale > 0.0f && scale <= 1.0f ? scale : 1.0f;
}

void xbox_vr_set_sprite_scale(float scale)
{
    VR_DEVICE_RUN(set_sprite_scale_run, scale);
}

/* A glow the title projected itself and drew with no depth (VR_EYES_GLOW):
 * its middle put back along its ray through this frame's world projection,
 * glow_dist away, and the sprite shrunk about that middle by the sprite
 * scale, so it spans what it would through the title's own camera. A:
 * x' = s x + (1 - s) cx w (likewise y), z' = (that distance's depth) w. */
static int eye_k_ray(float out[48], double s, double depth);

static int eye_k_glow(float out[48])
{
    /* RECOMP_VR_GLOW_TEST (research, glows off their lamps when looking up):
     * "noshrink" draws each glow at its own size (no shrink about its
     * middle), "nodepth" at the glow distance instead of its light's depth,
     * "plain" as the title's other sprites with depth (eye_k_3d alone). */
    static int test = -1;
    if (test < 0) {
        const char *v = getenv("RECOMP_VR_GLOW_TEST");
        test = !v ? 0 : !strcmp(v, "noshrink") ? 1 : !strcmp(v, "nodepth") ? 2 :
               !strcmp(v, "plain") ? 3 : 0;
        if (test)
            fprintf(stderr, "[VR] glow test: %s\n", v);
    }
    if (test == 3)
        return S.have_ref && eye_k_3d(S.ref_proj, -1, out);
    return eye_k_ray(out, test == 1 ? 1.0 : S.sprite_scale > 0.0f ? S.sprite_scale : 1.0,
                     test == 2 ? 0.0 : S.glow_depth > 0.0 ? S.glow_depth : 0.0);
}

/* The sprite (s: shrunk about its middle by s) or mesh (s 1: each vertex
 * along its own ray) put `depth` units along the view, or at the glow
 * distance when that is 0. */
static int eye_k_ray(float out[48], double s, double depth)
{
    VrM4 P, A, K;
    double d = S.glow_dist > 0.1 ? S.glow_dist : 6.0, zc, zw;
    int e;

    if (!S.have_ref || !eye_k_3d(S.ref_proj, -1, out))
        return 0;
    m4_from_rows(&P, S.ref_proj);
    /* The light's own depth where the title gives it (xbox_vr_set_glow_
     * depth): the glow is where the lamp is, in both eyes. */
    zc = (P.m[3][2] >= 0.0 ? 1.0 : -1.0) *
         (depth > 0.0 ? depth : d * S.upm);  /* w = P32 zc > 0 */
    zw = P.m[3][2] * zc + P.m[3][3];
    if (fabs(zw) < 1e-9)
        return 0;
    A = m4_ident();
    A.m[0][0] = s;
    A.m[0][3] = (1.0 - s) * S.sprite_mid[0];
    A.m[1][1] = s;
    A.m[1][3] = (1.0 - s) * S.sprite_mid[1];
    A.m[2][2] = 0.0;
    A.m[2][3] = (P.m[2][2] * zc + P.m[2][3]) / zw;
    for (e = 0; e < 3; e++) {
        m4_from_rows(&K, out + e * 16);
        K = m4_mul(&K, &A);
        m4_to_rows(&K, out + e * 16);
    }
    return 1;
}

void vr_core_set_draw_depth(float a, float b, int own)
{
    S.draw_za = a;
    S.draw_zb = b;
    S.draw_z_own = own;
    S.draw_z_fresh = 1;
}

/* A sprite the title projected itself and drew in a slice of depth of its
 * own, put back in the world (VR_EYES_WORLD_2D): out, made for a position
 * whose depth is in the reference projection's slice (eye_k_3d with
 * S.ref_proj), is made for one in the sprite's (a, b) instead, and gives
 * the eyes a depth in the sprite's slice again. A title that keeps its
 * first-person gun in front of the world by drawing it in a slice of the
 * depth buffer before the world's draws some sprites there too
 * (TimeSplitters 2's overheat steam, 0.0053-0.0092, the world 0.0092-1):
 * taken as the world's, every such depth is the world's nearest, and the
 * steam rising from the barrel was drawn 15 cm from the eyes along its
 * line of sight, whatever its distance, in both eyes. Now it is where the
 * title put it, and still in front of the world as the title meant it to
 * be, tested against the gun in the same slice. A sprite in the
 * reference's own slice, or with none of its own, is left as it was. */
static int sprite_own_depth(int ok, float out[48], int own, float a, float b)
{
    float ra_ = S.ref_z_set ? S.ref_za : 1.0f, rb_ = S.ref_z_set ? S.ref_zb : 0.0f;
    double ra, rb, la, lb;
    int e, r;

    if (!ok || !own || fabsf(a) < 1e-9f || fabsf(ra_) < 1e-9f || (a == ra_ && b == rb_))
        return ok;
    ra = (double)ra_ / a;               /* its z / w into the reference's */
    rb = rb_ - b * ra;
    la = (double)a / ra_;               /* and the eye's back into its own */
    lb = b - rb_ * la;
    for (e = 0; e < 3; e++) {
        float *k = out + e * 16;
        for (r = 0; r < 4; r++) {
            k[r * 4 + 3] = (float)(k[r * 4 + 3] + k[r * 4 + 2] * rb);
            k[r * 4 + 2] = (float)(k[r * 4 + 2] * ra);
        }
        for (r = 0; r < 4; r++)
            k[8 + r] = (float)(la * k[8 + r] + lb * k[12 + r]);
    }
    if (S.band_sprites++ < 3 || S.band_sprites % 5000 == 0)
        fprintf(stderr, "[VR] sprites drawn in a slice of depth of their own (z %.6g x + %.6g; the "
                "world's %.6g x + %.6g) put back in the world at their own distance, drawn in their "
                "slice (%lu)\n", (double)a, (double)b, (double)ra_, (double)rb_, S.band_sprites);
    return ok;
}

int vr_core_eye_clip(const float *proj_rows, int kind, const float *mv_rows, float out[48])
{
    int hand = -1;
    /* This draw's own slice of depth, when the caller said it (the device's
     * draws do; lights and haze hand over the title's bare projection). */
    int z_fresh = S.draw_z_fresh, z_own = z_fresh && S.draw_z_own;
    float za = z_fresh ? S.draw_za : 1.0f, zb = z_fresh ? S.draw_zb : 0.0f;

    S.draw_z_fresh = 0;
    memset(out + 32, 0, 16 * sizeof(float));    /* the scope sees only what fills it below */
    if (!eyes_on())
        return 0;
    if (kind == VR_EYES_HUD) {
        S.hud_draws++;
        return eye_k_hud(out);
    }
    if (kind == VR_EYES_GUN_HUD_LEFT || kind == VR_EYES_GUN_HUD_RIGHT) {
        /* On the gun; on the HUD plane if it cannot be put there now. */
        S.hud_draws++;
        return eye_k_gun_hud(kind == VR_EYES_GUN_HUD_LEFT ? XBOX_VR_HAND_LEFT : XBOX_VR_HAND_RIGHT, out) ||
               eye_k_hud(out);
    }
    if (kind == VR_EYES_WRIST_HUD_A || kind == VR_EYES_WRIST_HUD_B) {
        /* On the wrist; on the HUD plane if it cannot be put there now. */
        S.hud_draws++;
        return eye_k_wrist_hud(kind - VR_EYES_WRIST_HUD_A, out) || eye_k_hud(out);
    }
    if (kind == VR_EYES_GLOW) {
        static double said;
        S.sprite_draws++;
        if (S.now >= said) {
            /* Research (glows off their lamps in the headset): the
             * projection a glow is put back through, against the last 3D
             * draw's and the near plane the world is told apart by. */
            said = S.now + 2.0;
            fprintf(stderr, "[VR] glow drawn: middle %.3f %.3f, depth %.2f, shrink %.4f; through "
                    "the world's projection x %.4f y %.4f near %.4f (have %d, world near %.4f); "
                    "the last 3D draw's x %.4f y %.4f near %.4f\n",
                    S.sprite_mid[0], S.sprite_mid[1], S.glow_depth, S.sprite_scale,
                    S.ref_proj[0], S.ref_proj[5], proj_near(S.ref_proj), S.have_ref, S.world_near,
                    S.last_proj[0], S.last_proj[5], proj_near(S.last_proj));
        }
        {
            int ok = eye_k_glow(out);
            static double said_k;
            if (ok && S.now >= said_k) {
                /* Research: everything a glow is placed with, to put it
                 * through by hand against a screenshot: the title's
                 * projection, the left eye's matrix, that eye's tangents,
                 * and the camera's pitch against the head's. */
                int r;
                said_k = S.now + 2.0;
                fprintf(stderr, "[VR] glow placed: middle %.4f %.4f depth %.3f shrink %.4f; camera pitch %.2f "
                        "head pitch %.2f deg; eye0 tangents l %.4f r %.4f u %.4f d %.4f\n",
                        S.sprite_mid[0], S.sprite_mid[1], S.glow_depth, S.sprite_scale,
                        q_pitch(S.cam.q) * 180.0 / M_PI, q_pitch(S.v.head.q) * 180.0 / M_PI,
                        S.v.tan_l[0], S.v.tan_r[0], S.v.tan_u[0], S.v.tan_d[0]);
                for (r = 0; r < 4; r++)
                    fprintf(stderr, "[VR]   P r%d % .6g % .6g % .6g % .6g   K0 r%d % .6g % .6g % .6g % .6g\n",
                            r, S.ref_proj[r * 4], S.ref_proj[r * 4 + 1], S.ref_proj[r * 4 + 2],
                            S.ref_proj[r * 4 + 3], r, out[r * 4], out[r * 4 + 1], out[r * 4 + 2],
                            out[r * 4 + 3]);
            }
            return ok;
        }
    }
    if (kind == VR_EYES_HAZE) {
        S.sprite_draws++;
        return eye_k_ray(out, 1.0, 0.0);
    }
    if (kind == VR_EYES_GUN_2D_LEFT || kind == VR_EYES_GUN_2D_RIGHT) {
        int h = kind == VR_EYES_GUN_2D_LEFT ? XBOX_VR_HAND_LEFT : XBOX_VR_HAND_RIGHT;
        if (S.gun_sprite_snap && eye_k_gun_sprite(h, out)) {
            S.sprite_draws++;
            return 1;
        }
        if (!S.have_ref)
            return 0;
        S.sprite_draws++;
        return eye_k_3d(S.ref_proj, h, out);
    }
    if (kind == VR_EYES_WORLD_2D && S.have_ref && S.world_sprites) {
        /* The title says these are the world's (its particles): in the
         * world, wherever they are (the first 3, then one in 5000). */
        if (S.world_sprites_kept++ < 3 || S.world_sprites_kept % 5000 == 0)
            fprintf(stderr, "[VR] sprites the title draws as the world's (its particles) left in the "
                    "world, never moved with a gun (%lu)\n", S.world_sprites_kept);
    } else if (kind == VR_EYES_WORLD_2D && S.have_ref) {
        /* A sprite at the title's own gun's muzzle (a muzzle flash the game
         * drew among its other sprites, not while drawing the gun): with
         * the gun onto the hand, as a flash drawn with the gun goes. Left
         * in the world it hung where the game's own gun is, beside the
         * one in the hand. */
        int h = muzzle_sprite_hand();
        if (h >= 0) {
            S.sprite_draws++;
            return sprite_own_depth(eye_k_3d(S.ref_proj, h, out), out, z_own, za, zb);
        }
    }
    if (kind == VR_EYES_WORLD_2D) {
        /* Its screen position and depth are in the same screen and depth
         * buffer as the world's, which this frame's world projection (as
         * folded, d3d8_vsh_bound_projection_rows) maps the camera's space
         * to: so that projection's inverse puts it back where it is, and it
         * is drawn for each eye as the world is. */
        if (!S.have_ref)
            return 0;
        S.sprite_draws++;
        return sprite_own_depth(eye_k_3d(S.ref_proj, -1, out), out, z_own, za, zb);
    }
    if (!proj_rows)
        return 0;
    if (kind == VR_EYES_GUN_LEFT)
        hand = XBOX_VR_HAND_LEFT;
    else if (kind == VR_EYES_GUN_RIGHT)
        hand = XBOX_VR_HAND_RIGHT;
    if (hand >= 0 && mv_rows && S.anchor_fresh[0] && S.anchor_fresh[1] && !S.tag_exact) {
        /* Two guns: a draw goes with the gun its model sits at, whichever
         * hand it was drawn for (unless the title says its tags are exact,
         * xbox_vr_set_draw_hand_exact: TimeSplitters 2's fists, whose left
         * arm's shoulder ring sits about midway between the two fists and
         * went to the right hand on most characters). TimeSplitters 2 draws
         * the first piece of one gun before it sets that gun's model-view,
         * so the piece is placed at the other gun (dual Tommy guns: the left
         * gun's first piece, and the right gun's first of a later pass). On a
         * flat screen the two guns are alike and nobody sees it; moved with
         * the hand it was drawn for, the piece floated a gun's width off
         * it. */
        double d[2];
        int h, near;
        for (h = 0; h < 2; h++) {
            double dx = mv_rows[3] - S.anchor[h][0], dy = mv_rows[7] - S.anchor[h][1];
            double dz = mv_rows[11] - S.anchor[h][2];
            d[h] = dx * dx + dy * dy + dz * dz;
        }
        near = d[XBOX_VR_HAND_RIGHT] < d[XBOX_VR_HAND_LEFT] ? XBOX_VR_HAND_RIGHT : XBOX_VR_HAND_LEFT;
        if (near != hand) {
            static int said;
            if (!said++)
                fprintf(stderr, "[VR] a gun draw for one hand sits at the other gun (its "
                        "model-view): drawn with that gun's hand\n");
            hand = near;
            S.gun_moved_over++;
        }
    }
    if (hand < 0) {
        double z = proj_near(proj_rows);
        memcpy(S.last_proj, proj_rows, sizeof S.last_proj);
        /* The first-person gun, found without the title's help, by a near
         * plane much nearer than the world's (many shooters draw it so, to
         * keep it out of walls; TimeSplitters 2 does not, and is found by
         * its own tags). The world's is last frame's commonest. So that a
         * world drawn through several projections never loses a part of
         * itself to the hand, a near plane only counts as the gun's when it
         * drew at most a quarter of last frame's 3D draws, and the draw says
         * where its root is (it reads a model-view). It goes to the
         * player's gun hand. */
        if (z > 0.0)
            note_near(z);
        if (z > 0.0 && S.gun_detect && S.world_near > 0.0 && z < S.world_near * 0.75 &&
            mv_rows && few_last_frame(z)) {
            hand = S.left_handed ? XBOX_VR_HAND_LEFT : XBOX_VR_HAND_RIGHT;
            S.gun_by_near++;
        } else if (z > 0.0 && (S.world_near <= 0.0 || fabs(z - S.world_near) <= S.world_near * 0.01)) {
            /* The world's own projection, for the HUD's plane and the
             * sprites put back in the world (VR_EYES_WORLD_2D): only one
             * through the world's near plane (last frame's commonest). A sky
             * or backdrop drawn through a farther one maps depth to a
             * distance as many times greater -- TimeSplitters 2's lamp flames
             * came back in the right directions but far off, so enormous.
             *
             * And only one as wide as the world's (note_scale). In Aztec
             * Ruins, Ice Station and the arenas the sprites went back through
             * projections whose near planes were within 1% of the world's
             * (0.1494, 0.1500 against 0.1486), and a far brazier's flames
             * showed as a speck moving a fifth as fast as the world: what a
             * projection as narrow as the game's own camera before VR widened
             * it (0.21 of the width) would give. Not yet seen in a log: how
             * wide those projections are; the line below says. */
            float sx = fabsf(proj_rows[0]), sy = fabsf(proj_rows[5]);

            if (sx > 0.0f && sy > 0.0f && !note_scale(sx, sy)) {
                if (S.ref_refused++ < 6 || S.ref_refused % 3000 == 0)
                    fprintf(stderr, "[VR] a 3D draw through the world's near plane and another "
                            "projection (x %.4f y %.4f near %.4f; the world's x %.4f y %.4f): sprites "
                            "are not put back in the world through it (%lu)\n", (double)sx, (double)sy,
                            z, (double)S.world_scale[0], (double)S.world_scale[1], S.ref_refused);
            } else {
                memcpy(S.ref_proj, proj_rows, sizeof S.ref_proj);
                S.have_ref = 1;
                S.ref_za = za;          /* its slice of depth, the identity unless said */
                S.ref_zb = zb;
                S.ref_z_set = 1;
            }
        }
    }
    if (hand >= 0 && S.draw_tag != XBOX_VR_TAG_GUN_LEFT_PART &&
        S.draw_tag != XBOX_VR_TAG_GUN_RIGHT_PART) {
        /* The gun's own depth mapping, for the laser's depth test: a title
         * may draw its first-person gun into a slice of depth of its own
         * (TimeSplitters 2 narrows the range to 0.005-0.009 for it), and a
         * gun pixel read through the world's mapping came back 15 cm from
         * the eye whatever its distance. Not a piece drawn with the world
         * and moved to the hand (the PART tags): that is the world's. */
        int k, changed = !S.gun_zw_set[hand];
        for (k = 0; k < 8; k++)
            if (fabsf(S.gun_zw[hand][k] - proj_rows[8 + k]) > 1e-6f * (1.0f + fabsf(proj_rows[8 + k])))
                changed = 1;
        if (changed) {
            static int said;
            memcpy(S.gun_zw[hand], proj_rows + 8, sizeof S.gun_zw[hand]);
            S.gun_zw_set[hand] = 1;
            if (said++ < 4)
                fprintf(stderr, "[VR] the %s gun's depth rows: z %.6g %.6g %.6g %.6g, w %.6g %.6g "
                        "%.6g %.6g\n", hand ? "right" : "left", proj_rows[8], proj_rows[9],
                        proj_rows[10], proj_rows[11], proj_rows[12], proj_rows[13], proj_rows[14],
                        proj_rows[15]);
        }
    }
    if (hand >= 0) {
        /* Each hand's gun is moved from its own root, the first of its
         * draws this frame, unless the title named one (anchor_set). */
        if (mv_rows && !S.anchored[hand] && S.draw_tag != XBOX_VR_TAG_GUN_LEFT_PART &&
            S.draw_tag != XBOX_VR_TAG_GUN_RIGHT_PART) {
            S.anchored[hand] = 1;
            memcpy(S.gun_mv[hand], mv_rows, sizeof S.gun_mv[hand]);
            vr_core_auto_gun_anchor(hand, mv_rows);
        }
        S.gun_draws[hand]++;
    }
    return eye_k_3d(proj_rows, hand, out);
}

unsigned vr_core_eye_generation(void) { return S.gen; }

int xbox_vr_single_pass(void)
{
    read_settings();
    return S.enabled && S.single_pass && S.multiview_ok;
}

int xbox_vr_eyes_now(void) { return eyes_on(); }

void xbox_vr_scene_laser(struct RhiView *rtv, struct RhiView *dsv, unsigned w, unsigned h)
{
    if (S.enabled)
        vr_rt_scene_laser(rtv, dsv, w, h);
}

void vr_core_set_multiview(int ok)
{
    read_settings();
    S.multiview_ok = ok ? 1 : 0;
}

void vr_core_eye_frame(void)
{
    int k, best = -1;

    for (k = 0; k < S.n_nears; k++)
        if (best < 0 || S.near_count[k] > S.near_count[best])
            best = k;
    if (best >= 0)
        S.world_near = S.nears[best];
    memcpy(S.last_nears, S.nears, sizeof S.nears);
    memcpy(S.last_count, S.near_count, sizeof S.near_count);
    S.last_n = S.n_nears;
    for (k = 0, S.last_total = 0; k < S.n_nears; k++)
        S.last_total += S.near_count[k];
    /* The world's width (note_scale): the commonest through its near plane. */
    for (k = 0, best = -1; k < S.n_scales; k++)
        if (best < 0 || S.scale_count[k] > S.scale_count[best])
            best = k;
    if (best >= 0) {
        S.world_scale[0] = S.scales[best][0];
        S.world_scale[1] = S.scales[best][1];
    }
    if (S.n_nears && ++S.eye_frames % 600 == 1)
        fprintf(stderr, "[VR] single pass: the world's near plane %.4f; gun draws %d left, "
                "%d right (%d by near plane); %d HUD draws; %d sprites put back in the world "
                "(through a projection with near plane %.4f, x %.4f y %.4f); near planes seen:",
                S.world_near, S.gun_draws[0], S.gun_draws[1], S.gun_by_near, S.hud_draws,
                S.sprite_draws, proj_near(S.ref_proj), fabs((double)S.ref_proj[0]),
                fabs((double)S.ref_proj[5]));
    if (S.n_nears && S.eye_frames % 600 == 1) {
        for (k = 0; k < S.n_nears; k++)
            fprintf(stderr, " %.4f x%d", S.nears[k], S.near_count[k]);
        fprintf(stderr, "; through it, widths");
        for (k = 0; k < S.n_scales; k++)
            fprintf(stderr, " x %.4f y %.4f x%d", (double)S.scales[k][0], (double)S.scales[k][1],
                    S.scale_count[k]);
        fputc('\n', stderr);
    }
    S.n_nears = 0;
    S.n_scales = 0;
    gun_delta_frame();
    S.anchored[0] = S.anchored[1] = 0;
    S.two_guns_prev = S.anchor_fresh[0] && S.anchor_fresh[1];
    S.anchor_fresh_any = S.anchor_fresh[0] || S.anchor_fresh[1];
    S.anchor_fresh[0] = S.anchor_fresh[1] = 0;
    S.gun_moved_over = 0;
    S.piece_i[0] = S.piece_i[1] = 0;
    S.gun_draws[0] = S.gun_draws[1] = S.gun_by_near = S.hud_draws = S.sprite_draws = 0;
    S.gen++;
}

/* ── the panels ───────────────────────────────────────────────────────── */

void vr_core_wheel_view(VrWheelView *out)
{
    memset(out, 0, sizeof *out);
    out->open = S.open;
    out->hand = S.hand;
    out->items = S.items;
    out->nitems = S.nitems;
    out->ring = S.open && S.ring;
    memcpy(out->ring_item, S.ring_item, sizeof S.ring_item);
    out->ring_outer = S.ring_outer;
    out->ring_sel = S.ring_sel;
    out->ring_held = -1;
    {
        int k;
        for (k = 0; k < VR_RING_SLOTS; k++)
            if (S.ring_item[k] >= 0 && S.ring_item[k] < S.nitems && S.items[S.ring_item[k]].id == S.current_id)
                out->ring_held = k;
    }
}

float vr_core_hud_distance(void)    { read_settings(); return S.hud_dist; }
float vr_core_hud_height_deg(void)  { read_settings(); return S.hud_deg; }
float vr_core_screen_distance(void) { read_settings(); return S.screen_dist; }
float vr_core_screen_width_deg(void){ read_settings(); return S.screen_deg; }
VrPose vr_core_body(void)           { return S.body; }

/* ── the title's API (xbox_vr.h) ──────────────────────────────────────── */

int  xbox_vr_active(void)  { return S.active; }
int  xbox_vr_enabled(void) { return S.enabled; }
void xbox_vr_set_mode(int mode)
{
    mode = mode == XBOX_VR_MODE_STEREO ? mode : XBOX_VR_MODE_SCREEN;
    if (mode == S.mode)
        return;
    /* Read by the title's own calls as much as by its draws: changed with
     * the device thread idle. */
    xbox_D3D8DeviceSync("the VR mode changed");
    S.mode = mode;
}
int  xbox_vr_mode(void) { return S.mode; }

void xbox_vr_set_world_scale(float units_per_metre)
{
    read_settings();
    xbox_D3D8DeviceSync("the world's scale");   /* the title reads it back too */
    /* A player's setting wins over the title's. */
    if (units_per_metre > 0.0f && !recomp_config_lookup("RECOMP_VR_UNITS_PER_METRE", "vr_units_per_metre"))
        S.upm = units_per_metre;
}
float xbox_vr_world_scale(void) { read_settings(); return (float)S.upm; }

static void to_pose(const VrPose *in, XboxVrPose *out, int valid)
{
    out->q[0] = (float)in->q.x; out->q[1] = (float)in->q.y;
    out->q[2] = (float)in->q.z; out->q[3] = (float)in->q.w;
    out->p[0] = (float)in->p.x; out->p[1] = (float)in->p.y; out->p[2] = (float)in->p.z;
    out->valid = valid;
}

void xbox_vr_head(XboxVrPose *out)
{
    to_pose(&S.v.head, out, S.v.valid);
}

void xbox_vr_head_angles(float *yaw, float *pitch)
{
    double y = 0, p = 0;
    if (S.v.valid) {
        y = q_yaw(S.v.head.q) - q_yaw(S.body.q);
        while (y > M_PI) y -= 2 * M_PI;
        while (y < -M_PI) y += 2 * M_PI;
        p = q_pitch(S.v.head.q);
    }
    if (yaw) *yaw = (float)y;
    if (pitch) *pitch = (float)p;
    S.given_yaw = y;
    S.given_pitch = p;
    S.have_given = S.v.valid;
}

void xbox_vr_set_camera_from_head(int on)
{
    xbox_D3D8DeviceSync("the camera from the head");   /* as the camera's lift */
    if (!on)
        S.have_given = 0;
    S.cam_from_head_next = on ? 1 : 0;
    S.cam_from_head = S.cam_from_head_next;
    update_camera();
}

/* In camera space every corner ray must stay inside +/-58 degrees
 * on both axes. The narrower 132-degree square then still provides at
 * least eight degrees of extra visibility. The projection used to draw
 * each eye stays unchanged. The scope may aim outside either eye. */
static int cull_fits(VrQ view, double left, double right, double down, double up)
{
    VrQ q = q_mul(q_conj(S.cam.q), view);
    if (!(left < 0 && right > 0 && down < 0 && up > 0))
        return 0;
    for (int i = 0; i < 4; i++) {
        VrV3 d = q_rotate(q, v3(i & 1 ? right : left, i & 2 ? up : down, -1));
        if (!(fabs(d.x) < -1.60 * d.z && fabs(d.y) < -1.60 * d.z))
            return 0;
    }
    return 1;
}

float xbox_vr_cull_width(void)
{
    int safe = S.active && S.cam_from_head && S.have_given && S.v.valid &&
               S.mode == XBOX_VR_MODE_STEREO && !S.menu_open && !S.title_menu &&
               v3_len(v3_sub(S.v.head.p, S.cam.p)) < 0.12;
    for (int e = 0; safe && e < 2; e++)
        safe = cull_fits(S.v.eye[e].q, S.v.tan_l[e], S.v.tan_r[e], S.v.tan_d[e], S.v.tan_u[e]);
    if (safe && S.scope_vis && S.sight != XBOX_VR_SIGHT_DOT) {
        double t = S.scope_t;
        safe = cull_fits(S.scope_cam.q, -t, t, -t, t);
    }
    if (!safe)
        S.cull_safe = 0;
    else if (!S.cull_checked && S.cull_safe < 12)
        S.cull_safe++;
    S.cull_checked = 1;
    return S.cull_safe >= 12 ? 132.0f : 140.0f;
}

static VrPose camera_space(VrPose tracking)
{
    return pose_mul(pose_inv(S.cam), tracking);
}

/* Camera space is the title's view axes with z forward (xbox_vr.h), the
 * same for every title: whichever way its projection's w points only says
 * how its renderer is fed (S.flip_z, eye_delta), not what a title is handed
 * here. Tracking space has -z forward, so z is mirrored always. (It once
 * followed S.flip_z, which is 0 for a right-handed projection such as
 * TimeSplitters 2's: its shots went backwards and hit only close up.) */
int xbox_vr_hand_aim(int hand, float origin[3], float dir[3])
{
    VrPose a;
    VrV3 d;
    const double s = -1.0;

    if (hand < 0 || hand > 1 || !S.v.hand_valid[hand])
        return 0;
    a = camera_space(S.v.aim[hand]);
    d = q_rotate(a.q, v3(0, 0, -1));
    origin[0] = (float)(a.p.x * S.upm);
    origin[1] = (float)(a.p.y * S.upm);
    origin[2] = (float)(a.p.z * S.upm * s);
    dir[0] = (float)d.x;
    dir[1] = (float)d.y;
    dir[2] = (float)(d.z * s);
    return 1;
}

/* 3D SOUND (sound placed by where the player is, and directional): whether
 * a 3D voice is heard through the head model (src/hle/hle_dsound_3d.c),
 * which is while VR runs with the setting on; and the head's roll, radians,
 * + with the right ear up, which the title's camera does not have. Read
 * from the sound's own thread, once per submission: a float and two ints,
 * each written whole. */
int xbox_vr_ears(float *roll)
{
    if (!S.ears || !S.active)
        return 0;
    *roll = S.v.valid ? S.ear_roll : 0.0f;
    return S.ears == 2 ? 2 : 1;
}

/* ROOM ECHO: whether a title's own room for its level (xbox_DSoundSetRoom)
 * is heard, while VR runs. Read from the sound's service thread. */
int xbox_vr_room_echo(void)
{
    return S.room && S.active;
}

/* 3D sound by the head now (xbox_vr_sound_head). The head against the
 * camera is worked out here, on whichever thread moved either (the views
 * each headset frame, the title's camera each of its frames), and read on
 * the audio device's thread many times a second. A sequence count guards
 * it: odd while it is being written, and a reader that sees it change
 * under it tries again, a few times, then goes without for that block --
 * neither side ever waits. Two writers at once (the views and the title's
 * camera, on two threads) is possible: the one that finds the other
 * writing leaves it, since the other's is as new. */
#if defined(_MSC_VER)
#include <intrin.h>
/* x86 and x64: stores and loads keep their order on the processor, so the
 * compiler must only be kept from moving them. */
#define SOUND_FENCE()       _ReadWriteBarrier()
#define SOUND_TAKE(p)       (_InterlockedExchange((volatile long *)(p), 1L) == 0L)
#define SOUND_GIVE(p)       ((void)_InterlockedExchange((volatile long *)(p), 0L))
#else
#define SOUND_FENCE()       __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define SOUND_TAKE(p)       (__atomic_exchange_n((p), 1L, __ATOMIC_ACQUIRE) == 0L)
#define SOUND_GIVE(p)       __atomic_store_n((p), 0L, __ATOMIC_RELEASE)
#endif

static struct {
    volatile long seq, writing;
    volatile int  ok;
    volatile float v[12];               /* right, up, ahead, pos: XboxVrSoundHead's order */
} g_sound_head;
static volatile int g_local_players;    /* xbox_vr_set_local_players: 0 not said */

static void sound_head_publish(void)
{
    static int said = -1;
    float v[12];
    int ok = S.active && S.v.valid && S.cam_from_head && S.ears && g_local_players == 1, k;

    if (ok) {
        /* The head in the camera's frame; the title's axes have z ahead
         * where tracking space has -z, so every z is turned round. */
        VrPose h = pose_mul(pose_inv(S.cam), S.v.head);
        VrV3 r = q_rotate(h.q, v3(1, 0, 0)), u = q_rotate(h.q, v3(0, 1, 0));
        VrV3 a = q_rotate(h.q, v3(0, 0, -1));
        v[0] = (float)r.x; v[1] = (float)r.y;  v[2] = (float)-r.z;
        v[3] = (float)u.x; v[4] = (float)u.y;  v[5] = (float)-u.z;
        v[6] = (float)a.x; v[7] = (float)a.y;  v[8] = (float)-a.z;
        v[9] = (float)h.p.x; v[10] = (float)h.p.y; v[11] = (float)-h.p.z;
    }
    if (!SOUND_TAKE(&g_sound_head.writing))
        return;
    g_sound_head.seq++;                 /* odd: being written */
    SOUND_FENCE();
    g_sound_head.ok = ok;
    if (ok)
        for (k = 0; k < 12; k++)
            g_sound_head.v[k] = v[k];
    SOUND_FENCE();
    g_sound_head.seq++;                 /* even: whole */
    SOUND_GIVE(&g_sound_head.writing);
    /* Said when it changes, which is when play starts or stops (the camera
     * follows the head only in play) or the players change. */
    if (S.active && ok != said) {
        said = ok;
        fprintf(stderr, "[VR] 3D sound follows the head as it is heard: %s\n",
                ok ? "on (one player on this console, the camera following the head)"
                   : g_local_players == 1 ? "off (the camera is the title's own: a menu, a cutscene, "
                                            "or the head is not tracked)"
                   : g_local_players > 1 ? "off (more than one player on this console)"
                                         : "off (the title has not said how many players this "
                                           "console has: xbox_vr_set_local_players)");
    }
}

int xbox_vr_sound_head(XboxVrSoundHead *out)
{
    float v[12];
    long s1, s2;
    int tries, ok, k;

    for (tries = 0; tries < 4; tries++) {
        s1 = g_sound_head.seq;
        SOUND_FENCE();
        if (s1 & 1L)
            continue;
        ok = g_sound_head.ok;
        for (k = 0; k < 12; k++)
            v[k] = g_sound_head.v[k];
        SOUND_FENCE();
        s2 = g_sound_head.seq;
        if (s1 != s2)
            continue;
        if (!ok)
            return 0;
        memcpy(out->right, v, sizeof out->right);
        memcpy(out->up, v + 3, sizeof out->up);
        memcpy(out->ahead, v + 6, sizeof out->ahead);
        memcpy(out->pos, v + 9, sizeof out->pos);
        return 1;
    }
    return 0;
}

void xbox_vr_set_local_players(int count)
{
    if (count < 0)
        count = 0;
    if (count == g_local_players)
        return;
    g_local_players = count;
    sound_head_publish();
}

/* The head in camera space, in the title's units and axes (as
 * xbox_vr_hand_aim's origin): where the eyes are drawn from, about the
 * camera the title built its frame with. That camera has the head's turn,
 * not where it stands: a step or a lean since the last recentre is here
 * and nowhere in the title. A title that culls from its camera can cull
 * from here instead (TimeSplitters 2's rooms). 0 while the head is not
 * tracked. */
int xbox_vr_head_point(float out[3])
{
    VrPose h;

    if (!S.v.valid)
        return 0;
    h = camera_space(S.v.head);
    out[0] = (float)(h.p.x * S.upm);
    out[1] = (float)(h.p.y * S.upm);
    out[2] = (float)(-h.p.z * S.upm);
    return 1;
}

/* STEPS MOVE YOU (the body follows the head). Before this the eyes were
 * drawn from the head as it stands in the room, about the title's camera,
 * and nothing in the title's world held the head back: a step or a lean
 * since the last recentre took the view a metre from the player and
 * through a wall. Now the title takes the head's step across the floor each
 * time it walks its player, adds it to the stick's step, and lets its own
 * walls stop it; the body is put under the head as the step is taken, so
 * the eyes are drawn from the title's camera, where the player ended up,
 * plus only what the head moved since. A step the walls refused is dropped:
 * the view stays at the wall. In the camera's own axes turned about up
 * alone, so the head's pitch does not tilt it. */
int xbox_vr_take_head_step(float out[2])
{
    VrV3 d;

    out[0] = out[1] = 0.0f;
    if (!S.steps || !S.active || !S.v.valid || !S.have_body)
        return 0;
    d = v3_sub(S.v.head.p, S.body.p);
    d.y = 0.0;
    S.body.p.x = S.v.head.p.x;
    S.body.p.z = S.v.head.p.z;
    d = q_rotate(q_conj(q_from_yaw(q_yaw(S.cam.q))), d);
    out[0] = (float)(d.x * S.upm);
    out[1] = (float)(-d.z * S.upm);
    return 1;
}

int xbox_vr_gun_point(int hand, const float in[3], float out[3])
{
    VrM4 g;
    int k;

    out[0] = in[0]; out[1] = in[1]; out[2] = in[2];
    if (hand < 0 || hand > 1 || !S.v.hand_valid[hand])
        return 0;
    g = gun_matrix(hand);
    for (k = 0; k < 3; k++)
        out[k] = (float)(g.m[k][0] * in[0] + g.m[k][1] * in[1] + g.m[k][2] * in[2] + g.m[k][3]);
    return 1;
}

int xbox_vr_hand_grip(int hand, XboxVrPose *out)
{
    VrPose g;

    if (hand < 0 || hand > 1 || !S.v.hand_valid[hand]) {
        memset(out, 0, sizeof *out);
        return 0;
    }
    g = camera_space(S.v.grip[hand]);
    g.p = v3_scale(g.p, S.upm);
    /* z forward, always (see xbox_vr_hand_aim). */
    g.p.z = -g.p.z;
    g.q.x = -g.q.x;                         /* the mirror of z on a rotation */
    g.q.y = -g.q.y;
    to_pose(&g, out, 1);
    return 1;
}

/* How far a controller's trigger is pulled (0..1), as the gun in that hand
 * should see it: 0 unless playing in stereo, while the wheel is open, and
 * until both triggers are let go after it (the same rule as the pad's). */
int xbox_vr_control_down(const char *control)
{
    const VrControls *c = &S.c;
    int i, lh = S.left_handed;

    if (!control || !S.active || S.mode != XBOX_VR_MODE_STEREO || S.menu_open || S.open ||
        S.title_menu)
        return 0;
    for (i = 0; i < C_COUNT; i++)
        if (!strcmp(k_controls[i].key, control))
            break;
    switch (i) {
    case C_A_TAP:  return lh ? c->x : c->a;
    case C_B:      return lh ? c->y : c->b;
    case C_X:      return lh ? c->a : c->x;
    case C_Y:      return lh ? c->b : c->y;
    case C_LTRIG:  return c->trigger[lh ? 1 : 0] > 0.6f;
    case C_LGRIP:  return c->squeeze[0] > 0.6f;
    case C_RGRIP:  return c->squeeze[1] > 0.6f;
    case C_LCLICK: return c->stick_click[lh ? 1 : 0];
    case C_RCLICK: return c->stick_click[lh ? 0 : 1];
    case C_MENU:   return c->menu;
    default:       return 0;
    }
}

float xbox_vr_hand_trigger(int hand)
{
    if (hand < 0 || hand > 1 || !S.active || S.mode != XBOX_VR_MODE_STEREO || S.open ||
        S.fire_lock || S.title_menu)
        return 0.0f;
    return (float)S.c.trigger[hand];
}

/* The replay found the title's first-person gun (vr_core_gun_draw): its
 * root, where the title put it in front of the camera this frame, is the
 * anchor -- what goes to the hand -- unless the title named one. */
void vr_core_auto_gun_anchor(int hand, const float *mv_rows)
{
    if (hand < 0 || hand > 1 || S.anchor_set[hand])
        return;
    S.anchor[hand][0] = mv_rows[3];
    S.anchor[hand][1] = mv_rows[7];
    S.anchor[hand][2] = mv_rows[11];
    S.gen++;
}

static void set_gun_scale_run(const void *p)
{
    const VrSetArgs *a = (const VrSetArgs *)p;
    int hand = a->i[0];
    float k = a->f[0];

    if (hand < 0 || hand > 1 || !(k > 0.05f && k < 4.0f) || fabs(k - S.gun_title_scale[hand]) < 1e-4)
        return;
    S.gun_title_scale[hand] = k;
    S.gen++;
}

void xbox_vr_set_gun_scale(int hand, float k)
{
    VrSetArgs a;

    memset(&a, 0, sizeof a);
    a.i[0] = hand;
    a.f[0] = k;
    VR_DEVICE_RUN(set_gun_scale_run, a);
}

static void set_gun_anchor_run(const void *p)
{
    const VrSetArgs *a = (const VrSetArgs *)p;
    int hand = a->i[0];

    S.anchor_set[hand] = 1;
    S.anchor_fresh[hand] = 1;
    S.anchor[hand][0] = a->f[0];
    S.anchor[hand][1] = a->f[1];
    S.anchor[hand][2] = a->f[2];
    S.gen++;
}

void xbox_vr_set_gun_anchor(int hand, float x, float y, float z)
{
    VrSetArgs a;

    if (hand < 0 || hand > 1)
        return;
    memset(&a, 0, sizeof a);
    a.i[0] = hand;
    a.f[0] = x;
    a.f[1] = y;
    a.f[2] = z;
    VR_DEVICE_RUN(set_gun_anchor_run, a);
}

/* Set around nearly every draw of a gun or a hand: in turn with the draws. */
static void set_draw_tag_run(const void *p) { S.draw_tag = *(const int *)p; }
static void set_draw_hand_exact_run(const void *p) { S.tag_exact = *(const int *)p; }

void xbox_vr_set_draw_tag(int tag)
{
    T.draw_tag = tag;
    VR_DEVICE_RUN(set_draw_tag_run, tag);
}

void xbox_vr_set_draw_hand_exact(int on)
{
    on = on ? 1 : 0;
    VR_DEVICE_RUN(set_draw_hand_exact_run, on);
}

/* Set around a gun's sprite that belongs at its muzzle: in turn with the
 * draws, as the tag is. */
static void set_gun_sprites_at_muzzle_run(const void *p) { S.gun_sprite_snap = *(const int *)p; }

void xbox_vr_set_gun_sprites_at_muzzle(int on)
{
    on = on ? 1 : 0;
    VR_DEVICE_RUN(set_gun_sprites_at_muzzle_run, on);
}

int vr_core_gun_sprites_at_muzzle(void) { return S.gun_sprite_snap; }

/* Set around a title's particles: in turn with the draws, as the tag is. */
static void set_world_sprites_run(const void *p) { S.world_sprites = *(const int *)p; }

void xbox_vr_set_world_sprites(int on)
{
    on = on ? 1 : 0;
    VR_DEVICE_RUN(set_world_sprites_run, on);
}

int xbox_vr_draw_tag(void) { return xbox_D3D8DeviceSide() ? S.draw_tag : T.draw_tag; }

void xbox_vr_gun_fired(int hand, float strength)
{
    if (hand < 0 || hand > 1)
        return;
    if (strength <= 0) strength = 0.5f;
    if (strength > 1) strength = 1;
    S.recoil[hand] = strength;
    S.gen++;
    if (!S.title_haptics)
        haptic(hand, 0.4f + 0.6f * strength, 0.04f + 0.06f * strength, 0.0f);
}

void xbox_vr_haptic(int hand, float amplitude, float seconds, float frequency_hz)
{
    haptic(hand, amplitude, seconds, frequency_hz);
}

void xbox_vr_haptic_level(int hand, int channel, float level, float frequency_hz)
{
    if (hand < 0 || hand > 1 || channel < 0 || channel >= XBOX_VR_HAPTIC_LEVELS)
        return;
    S.hap[hand].lv[channel].val = level > 0.0f ? (level < 1.0f ? level : 1.0f) : 0.0f;
    S.hap[hand].lv[channel].freq = frequency_hz;
    S.hap[hand].lv[channel].at = S.now;
}

void xbox_vr_set_title_haptics(int on)
{
    if (S.title_haptics != !!on)
        fprintf(stderr, "[VR] haptics: %s\n", on ? "the title says what each hand feels"
                                                  : "the pad's motors onto the hands");
    S.title_haptics = !!on;
}

void xbox_vr_wheel_set_items(const XboxVrWheelItem *items, int count, int current_id)
{
    int i, k;

    read_settings();
    if (count > XBOX_VR_WHEEL_MAX)
        count = XBOX_VR_WHEEL_MAX;
    if (count < 0)
        count = 0;
    for (i = 0; i < count; i++) {
        S.items[i] = items[i];
        S.items[i].name[sizeof S.items[i].name - 1] = 0;
    }
    S.nitems = count;
    /* The hand wheel's wedges are places in this list; walking with it
     * open, a pickup can change the list under it (or empty it for a
     * moment: a call, a pause). Each wedge keeps its weapon (ring_id, from
     * ring_open). */
    if (S.open && S.ring)
        for (k = 0; k < VR_RING_SLOTS; k++) {
            S.ring_item[k] = -1;
            for (i = 0; i < S.nitems && S.ring_id[k] >= 0; i++)
                if (S.items[i].id == S.ring_id[k]) {
                    S.ring_item[k] = i;
                    break;
                }
        }
    S.current_id = current_id;
    wheel_index();
}

int xbox_vr_wheel_take_choice(void)
{
    int c = S.choice;
    S.choice = -1;
    return c;
}

int xbox_vr_wheel_open(void) { return S.open; }

float xbox_vr_take_turn(void)
{
    double t = S.turn_pending;
    S.title_turns = 1;
    S.turn_pending = 0;
    return (float)t;
}

/* Recoil eases back once a frame. */
void vr_core_frame_tick(double dt)
{
    int h;
    for (h = 0; h < 2; h++)
        S.recoil[h] *= exp(-RECOIL_DECAY * (dt > 0 && dt < 0.2 ? dt : 1.0 / 60.0));
    S.gen++;
}

/* ── the engine's side ────────────────────────────────────────────────── */

void xbox_vr_rumble(unsigned port, uint16_t left, uint16_t right)
{
    if (port != 0)
        return;
    S.rumble_l = left;
    S.rumble_r = right;
}

/* Called by the input path for port 0: while VR runs, the controllers are
 * the pad (a physical pad still adds to it). */
void xbox_vr_pad_merge(uint16_t *buttons, uint8_t analog[8], int16_t sticks[4])
{
    int i;

    if (!S.active) {
        g_pad_held.have = 0;
        return;
    }
    if (xbox_vr_menu_redrawing()) {
        *buttons = 0;
        memset(analog, 0, 8);
        memset(sticks, 0, 4 * sizeof *sticks);
        g_pad_held.have = 0;            /* nothing from before the menu is given again after it */
        return;
    }
    *buttons |= S.buttons;
    for (i = 0; i < 8; i++)
        if (S.analog[i] > analog[i])
            analog[i] = S.analog[i];
    for (i = 0; i < 4; i++)
        if (S.sticks[i])
            sticks[i] = S.sticks[i];
    pad_hold(buttons, analog, sticks);
}

int xbox_vr_prepare_device(void)
{
    return vr_rt_prepare_device();
}

void xbox_vr_device_failed(void)
{
    vr_rt_device_failed();
    S.enabled = 0;
    S.active = 0;
}

void xbox_vr_title_frame(int frame_whole)
{
    if (!S.enabled)
        return;
    vr_rt_title_frame(frame_whole);
}
