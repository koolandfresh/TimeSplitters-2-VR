/*
 * vr_internal.h -- the pieces of src/vr and what they say to each other.
 *
 *   vr_core.c     portable: the title's API (xbox_vr.h), the body frame and
 *                 recentring, the stereo matrices for each kept draw, the
 *                 Touch controllers as an Xbox pad, the weapon wheel's logic
 *   vr_openxr.c   Android: the OpenXR instance, session, swap chains, frame
 *                 loop and composition layers; built only for the Quest
 *   vr_none.c     everywhere else: no runtime, so VR is never on
 *   ../d3d/vr_draw.c  the GPU side of the panels: HUD alpha, the wheel
 *
 * The frame, once per title frame (hle_d3d8_interp_frame_end calls
 * xbox_vr_title_frame after the title's Swap):
 *
 *   runtime  waits for the headset's frame, locates the eyes and hands,
 *            hands them to core (vr_core_set_views)
 *   runtime  for each eye: hle_d3d8_vr_replay(EYE, eye) into a slot, which
 *            asks core for each draw's registers (vr_core_draw_registers),
 *            then resolves the slot onto that eye's image
 *   runtime  the HUD: hle_d3d8_vr_replay(HUD) -> the HUD panel; the wheel
 *   runtime  composes the layers and ends the frame
 *
 * Single pass (the default where the device draws multiview; vr_single_pass
 * 0 for the above): the eyes are located before the title draws, and its
 * own frame draws both into a two-layer scene (src/d3d/d3d8_vr_eyes.h):
 *
 *   title    reads the head (xbox_vr_head_angles), builds its camera, draws;
 *            the device asks core for each draw's two eye matrices
 *            (vr_core_eye_clip) and its vertex stage applies them
 *   runtime  after the Swap: waits for the headset's frame, resolves layer 0
 *            and 1 onto the eyes' images (one submission), ends the frame
 *            with the poses the frame was drawn with, shows it again for a
 *            second headset frame if one is due, then locates the eyes and
 *            hands for when the next title frame is expected on the headset
 *            (vr_core_set_views) and rolls core's per-frame state
 *            (vr_core_eye_frame). No replay, no HUD pass: the HUD is on a
 *            plane in the eyes' own pictures.
 */
#ifndef VR_INTERNAL_H
#define VR_INTERNAL_H

#include <stdint.h>
#include "xbox_vr.h"
#include "vr_math.h"

#ifdef __cplusplus
extern "C" {
#endif

/* What the runtime saw this frame, in tracking space. fov as tangents:
 * left and down negative. */
typedef struct VrViews {
    int    valid;
    VrPose eye[2];
    double tan_l[2], tan_r[2], tan_u[2], tan_d[2];
    VrPose head;
    VrPose grip[2], aim[2];
    int    hand_valid[2];
} VrViews;

/* The controllers, as sampled by the runtime (xrSyncActions). */
typedef struct VrControls {
    float trigger[2], squeeze[2];
    float stick_x[2], stick_y[2];
    int   stick_click[2];
    int   a, b, x, y, menu;             /* right lower/upper, left lower/upper */
    int   active[2];
} VrControls;

/* ── runtime -> core ── */
void vr_core_set_enabled(int on);
void vr_core_set_active(int on);
void vr_core_set_views(const VrViews *v);
void vr_core_set_controls(const VrControls *c, double now_s);
void vr_core_recenter(void);
/* Haptics the core wants played, drained by the runtime each frame. */
int  vr_core_take_haptic(int hand, float *amplitude, float *seconds, float *freq);

/* ── core -> runtime (vr_openxr.c, or vr_none.c) ── */
int  vr_rt_prepare_device(void);        /* before the renderer's device exists */
void vr_rt_device_failed(void);
void vr_rt_title_frame(int frame_whole);
int  vr_rt_refresh_hz(void);
/* Which headset this is, for the PERFORMANCE page's own preset for it
 * (vr_core.c k_perf: what a first start uses). By class, not by model: a
 * Quest Pro goes with the Quest 2 (the same generation of chip), a Quest 3S
 * and a Meta headset not known yet with the Quest 3. Known before OpenXR
 * starts (the eyes' size and SpaceWarp are chosen as the session is made).
 * RECOMP_VR_DEVICE=quest2|quest3|none says it by hand, on any platform. */
enum { VR_DEVICE_NONE, VR_DEVICE_QUEST2, VR_DEVICE_QUEST3 };
int  vr_rt_device(void);
/* What the runtime is doing, for the VR menu's PERFORMANCE page. */
typedef struct VrPerf {
    float    game_fps, game_hz;          /* recent stereo title cadence and display rate */
    float    title_ms, wait_ms;         /* a title frame, and waiting for the headset (last 5 s) */
    float    refresh, eye_scale;        /* now */
    unsigned eye_w, eye_h;
    int      nrates;
    float    rates[16];                 /* the display's rates */
    int      has_perf, has_layer;       /* CPU / GPU levels; the compositor's filters */
    float    gpu_ms;                    /* the GPU's work for a title frame (followed) */
    float    title_frame_ms;            /* this title frame's own time (MEASURE SETTINGS) */
    int      cpu_now, gpu_now;          /* the levels applied now (-1 none yet): Auto's choice */
} VrPerf;
void vr_rt_perf(VrPerf *out);
/* xbox_vr_full_rate_holds. */
int  vr_rt_full_rate_holds(void);
/* Whether the renderer can foveate (the PERFORMANCE page's FOVEATION). */
int  vr_rt_foveation_ok(void);
int  vr_rt_foveation_msaa(void);        /* foveation drawn under anti-aliasing too, now */
int  vr_rt_spacewarp_ready(void);       /* SpaceWarp's extension taken at the start */
int  vr_rt_menu_curves(void);           /* a curved VR menu can be drawn (a cylinder layer) */
int  vr_core_spacewarp(void);           /* SPACEWARP (PERFORMANCE page): 0 off, 1 on, 2 motion, 3 motion B */
/* SpaceWarp's vectors: the camera a frame's eyes were drawn about, and the
 * title's camera then (xbox_vr_set_title_camera), its rotation's columns
 * right, up, forward in the title's world. */
typedef struct {
    VrPose cam;
    double upm;
    int    have_title;
    double tpos[3], trot[9];
} VrSwCam;
void vr_core_sw_camera(VrSwCam *out);
int  vr_core_dynres(void);              /* DYNAMIC RESOLUTION (PERFORMANCE page) on now */
/* The lights the runtime leaves out for now to hold the frame rate (its
 * governor): bits, set by the runtime; and the next one worth leaving out
 * given the PERFORMANCE page's rows and what is out already (0: none). */
enum { VR_SHED_SHADOWS = 1, VR_SHED_AO = 2, VR_SHED_POOLS = 4, VR_SHED_GLOWS = 8 };
void vr_core_set_shed(int bits);
int  vr_core_shed_next(int shed);
unsigned vr_core_levels(unsigned *last);   /* xbox_vr_new_level's count, and the last level */
/* The level's name (xbox_vr_level_name), where the player is
 * (xbox_vr_note_pos; 0 until the title has said), and the graphics
 * preset's name: for the frame-rate summary a level (vr_openxr.c). */
const char *vr_core_level_name(void);
int vr_core_pos(float out[3]);
const char *vr_core_preset_name(void);
int  vr_core_level_heavy(void);            /* the last level came through xbox_vr_heavy_level */
int  vr_core_measuring(void);           /* MEASURE SETTINGS stepping now */
float vr_rt_dynres_scale(void);         /* the share of each side the scene is drawn at (1 whole) */
/* What the PERFORMANCE page asks for, applied by the runtime as it changes. */
typedef struct VrPerfWants {
    float refresh;                      /* Hz */
    int   cpu, gpu;                     /* 0 power saving, 1 low, 2 high, 3 boost, 4 Auto */
    int   supersample, sharpen;         /* the compositor's: 0 off, 1 normal, 2 quality, 3 Auto (sharpen only) */
    int   aniso;                        /* 1..16 */
    int   foveation;                    /* 0 off, 1 low, 2 medium, 3 high, 4 Auto */
    int   msaa_now;
} VrPerfWants;
void vr_core_perf_wants(VrPerfWants *out);
/* A number from the environment, then the VR menu's kept choices, then the
 * settings file, then this headset's preset where it has one for the key
 * (vr_eye_scale, vr_refresh, vr_msaa_v2, vr_spacewarp, vr_dynres), then
 * `fallback`: for what the runtime reads once (vr_eye_scale). */
double vr_core_kept(const char *env, const char *key, double fallback);
/* Every setting that decides a frame's work, in one line of the log
 * ("[VR] settings (<when>): ..."): what a log was measured under. */
void vr_core_log_settings(const char *when);

/* ── for the replay (hle_d3d8_interp.c) ── */
/* The registers one kept draw is drawn with for `eye`: `in` is the draw's
 * own, nregs float4s laid out as [projection (4) if proj_first >= 0]
 * [affine groups (4 each)]; `out` the same shape. */
void vr_core_draw_registers(int eye, const float *in, float *out, int has_proj,
                            int reads_proj, int groups, uint32_t group_mask, int tag);
/* The panels' state, for the runtime and vr_draw.c. */
#define VR_RING_SLOTS 16                /* the hand wheel: 8 wedges inside, 8 round them */
typedef struct VrWheelView {
    int   open;
    int   hand;                         /* which hand it is at */
    const XboxVrWheelItem *items;
    int   nitems;
    /* The hand wheel: its wedges clockwise from the top, the inner ring's
     * then the outer's (an index into items, -1 empty), whether the outer
     * ring has any, the one the hand is in (-1: the middle, no change) and
     * the one held (-1: none on it). */
    int   ring;
    int   ring_item[VR_RING_SLOTS];
    int   ring_outer;
    int   ring_sel;
    int   ring_held;
} VrWheelView;
void vr_core_wheel_view(VrWheelView *out);
/* The hand wheel's panel: its middle and the head's place when it opened
 * (tracking space: it faces that and stays there), and its width in
 * metres. 0 when it is not open. */
int  vr_core_ring_pose(VrV3 *middle, VrV3 *head, float *size);
/* Metres of the hand wheel's panel across (its 720 design units). */
#define VR_RING_PANEL_M 0.44f
/* The VR menu (both sticks clicked): its title, its page tabs, its rows (a
 * label on the left, a value on the right), which row is highlighted, and
 * two lines of help. While it is open the runtime holds the title
 * (vr_openxr.c, menu_pause). */
#define VR_MENU_ROWS  80              /* a title's page may have 50 (MapMaker), and its "show more" buttons */
#define VR_MENU_CHARS 32
/* The panel is 1.6 times as wide as it is tall: VR_MENU_W x VR_MENU_H
 * design units, whatever its image (2048 x 1280 in the headset). */
#define VR_MENU_W 1440.0f
#define VR_MENU_H 900.0f
#define VR_MENU_VALUE 20
#define VR_MENU_TABS  16              /* more than fit scroll (the rail's own bar) */
#define VR_MENU_OPTS  6                 /* a choice's options, drawn side by side */
enum { VR_ROW_ITEM = 0, VR_ROW_INFO, VR_ROW_TABS, VR_ROW_FIXED };
/* How a row is drawn (vr_draw_menu): its value as text; a switch; one of a
 * few options side by side (or, when they do not fit or there are more,
 * the value between arrows); a slider at `frac` with the value beside it
 * (and, where `arrows`, a step button at each end of its track);
 * a button (an action; buttons in a row of rows sit side by side); the
 * page row (the rail of pages down the left); RESUME (the rail's foot). */
enum { VR_CTL_TEXT = 0, VR_CTL_TOGGLE, VR_CTL_CHOICE, VR_CTL_SLIDER, VR_CTL_BUTTON, VR_CTL_PAGE,
       VR_CTL_RESUME, VR_CTL_PROGRESS };    /* PROGRESS: a bar filled to frac, its text beside it */
enum { VR_PLACE_SECTION = 0, VR_PLACE_TOP, VR_PLACE_ACTIONS, VR_PLACE_MORE };     /* VrMenuView.place */
typedef struct VrMenuView {
    int      open;
    int      live;                      /* the game goes on under it (vr_core_menu_live) */
    int      sel;                       /* highlighted row, or -1 */
    int      n;                         /* rows */
    char     title[VR_MENU_CHARS + 1];
    char     subtitle[120];             /* under the title, dim: what the page holds */
    char     brand[32];                 /* the top bar's name: the release's ("" the toolkit's) */
    char     group_name[3][12];         /* the rail's groups, by tab_group: a heading above each */
    int      ntabs, tab;                /* the page tabs (a VR_ROW_TABS row shows them) */
    char     tabs[VR_MENU_TABS][14];
    signed char tab_group[VR_MENU_TABS];/* the tabs in groups, a line between two: the toolkit's
                                           settings, the game's pages, the developer's */
    char     label[VR_MENU_ROWS][VR_MENU_CHARS + 1];
    char     value[VR_MENU_ROWS][VR_MENU_VALUE + 1];
    char     note[VR_MENU_ROWS][16];    /* dim, between them (a control's game action) */
    int      kind[VR_MENU_ROWS];        /* VR_ROW_* */
    uint32_t rgb[VR_MENU_ROWS];         /* a label's colour; 0 the usual */
    uint32_t tint[VR_MENU_ROWS];        /* a button's own colour (PAGE LOCK on: red); 0 the usual */
    int      ctl[VR_MENU_ROWS];         /* VR_CTL_* */
    char     section[VR_MENU_ROWS][28]; /* a heading above this row, or empty */
    /* Where a row is drawn: in the page's sections (0); the top bar, right
     * (1: RECENTRE, SCREENSHOT, RESUME); the bar of page actions above the
     * sections, which does not scroll (2: PAGE LOCK, PAGE DEFAULTS, QUIT);
     * or as a section's "Show N more" button, small, under its rows (3). */
    int      place[VR_MENU_ROWS];
    int      on[VR_MENU_ROWS];          /* a switch's state */
    int      nopt[VR_MENU_ROWS], cur[VR_MENU_ROWS];     /* a choice's options, which is set */
    char     opt[VR_MENU_ROWS][VR_MENU_OPTS][12];
    float    frac[VR_MENU_ROWS];        /* a slider's place, 0..1 */
    float    frac0[VR_MENU_ROWS];       /* ... and where its zero is (it fills from there) */
    int      arrows[VR_MENU_ROWS];      /* a slider with a step button at each end of its track */
    /* The step button a trigger holds down (its row, and its steps as the
     * hit's arg), drawn pressed; step_arg 0: none. */
    int      step_row, step_arg;
    char     help[2][72];               /* "key|what" pairs, two spaces apart */
    char     build[96];                 /* what this build is, at the panel's foot; "" none */
    float    hold;                      /* the button test: 0..1 of the hold that leaves it */
    /* The pointer (as the title's menus have): a dot where the hand points,
     * in the design's units (0..720 across the panel), and whether the
     * highlight is where it put it -- then the rows are not scrolled to keep
     * the highlight in view, which would move them under the dot. */
    int      ptr_on, ptr_sel;
    float    ptr_x, ptr_y;
    /* The grab bar under the panel: 0 as it is, 1 pointed at, 2 held (the
     * panel follows the hand). And the title's mark (xbox_vr_menu_icon):
     * NULL for the toolkit's clock. */
    int      handle;
    const unsigned char *icon;
    int      icon_size;
    /* The title's line in the middle of the foot (xbox_vr_menu_link), or
     * NULL. */
    const char *link;
    const char *update;         /* "Update available: v1.1.6" (menu_update), or NULL */
    /* The WHAT'S NEW window over the panel (an update asked for): open, its
     * heading, the notes of the releases since this build (lines: '#' a
     * release's heading, "- " a point), what the updater says while it
     * fetches them, how far they are scrolled (lines), and whether there is
     * a release to install. */
    int      news_open, news_ready, news_scroll;
    char     news_title[48];
    char     news_status[VR_MENU_VALUE + 1];
    const char *news_text;
    /* The scroll bar held by a hand (trigger or grip): where, 0..1 of the
     * page's scroll (-1: not held). Let go, the rows stay where it left
     * them until the stick moves the highlight. */
    float    scroll_set;
    /* The same for the rail of pages, which scrolls when there are more
     * tabs than fit (its own scroll bar): 0..1, -1 not held. */
    float    tab_scroll_set;
    /* The panel's right-hand column: the highlighted row (or the page, when
     * the rail is), a few sentences on what it does, and what it is now. */
    char     about_title[VR_MENU_CHARS + 1];
    char     about[420];
    char     about_now[VR_MENU_VALUE + 1];
    /* ... above that, on a page the title draws a picture for
     * (xbox_vr_page_canvas), the picture: its shapes (the title's, 0..1 of
     * a square), a heading and a caption. has_canvas 0: none. */
    int      has_canvas, nshapes;
    const XboxVrShape *shapes;
    char     canvas_head[28], canvas_caption[64];
} VrMenuView;
/* What is under a point on the menu's panel (design units), as the last
 * drawn panel laid it out (vr_draw_menu): a row (`row`, the view's index),
 * one option of a choice (arg), the left or right arrow of a choice, a
 * slider's track (t0..t1, across which it goes 0..1), a page tab (arg), or
 * the scroll bar: its track or its thumb (t0..t1 the heights the thumb's
 * middle goes between, top to bottom of the scroll; mid where it is now);
 * or the rail's scroll bar, the same; or a slider's step button (arg: the steps
 * it takes, below zero down). 0 where there is nothing. */
enum { VR_HIT_ROW = 1, VR_HIT_OPT, VR_HIT_LEFT, VR_HIT_RIGHT, VR_HIT_SLIDER, VR_HIT_TAB,
       VR_HIT_SCROLL, VR_HIT_THUMB, VR_HIT_TAB_SCROLL, VR_HIT_TAB_THUMB, VR_HIT_STEP, VR_HIT_MOVE,
       VR_HIT_UPDATE,                    /* the foot's "Update available" */
       VR_HIT_NEWS };                    /* the WHAT'S NEW window: arg 0 INSTALL, 1 NOT NOW,
                                          * 2 up, 3 down, 4 the notes */
/* The grab bar's middle, design units down the image: under the panel, in
 * the image's margin (vr_draw.c's P_Y1 is above it). */
#define VR_MENU_HANDLE_Y (VR_MENU_H - 19.0f)
typedef struct VrMenuHit {
    int   kind, row, arg;
    float t0, t1;
    float mid;
} VrMenuHit;
int  vr_draw_menu_hit(float x, float y, VrMenuHit *out);
/* The furthest the WHAT'S NEW window's notes scroll (lines), as the last
 * drawn panel laid them out. */
int  vr_draw_menu_news_max(void);
/* The menu's panel and the hands' aim, each headset frame while it is open
 * (vr_openxr.c): flat (radius 0), `panel` is its centre, +z towards the
 * head, w x h metres; curved, `panel` is the middle of the cylinder it is a
 * piece of (the head, as it opened), its -z the panel's middle, the panel
 * w metres round and h tall at `radius`. */
void vr_core_menu_aim(const VrPose *panel, float w, float h, float radius, const VrPose aim[2],
                      const int valid[2]);
/* The panel as the GAME page's MENU PANEL rows set it: its width and height
 * (metres; twice as wide as tall), how far ahead, and curved or flat. */
void vr_core_menu_panel(float *w, float *h, float *dist, int *curved);
/* The hand holding the grab bar (0 left, 1 right; -1 none): the runtime
 * moves the panel with it (vr_openxr.c, menu_move). */
int  vr_core_menu_moving(void);
/* RECENTRE was pressed since the last call: the panel goes back to its
 * place ahead of the head (once: the call clears it). */
int  vr_core_menu_place_reset(void);
/* The scope's lens, for the runtime (a quad on the gun's eyepiece showing
 * the scene's third layer): on, where (tracking space), how wide (metres),
 * and the square of the layer to show (the half-height of the layer it
 * spans: the layer's aspect is the runtime's). */
typedef struct VrScopeView {
    int    mounted;                     /* sight without a handheld lens */
    int    on;
    VrPose lens;
    float  size;
    int    sight;                       /* XBOX_VR_SIGHT_*: a dot sight has no third view */
} VrScopeView;
void vr_core_scope_view(VrScopeView *out);
/* The HUD's own layer (vr_engine.h, VR_HUD_PIECE_*): whether it is wanted
 * (the HUD page's HUD DRAWN), and each piece as the title's frame placed
 * it, its part of the layer's image shown as a quad: fixed to the head (in
 * the view's space) or in the room (tracking space), its middle and turn,
 * facing the head, and its size in metres. vr_core_hud_pieces says which
 * were placed since it was last asked (bits) and forgets them. */
typedef struct VrHudPiece {
    int    in_view;
    VrPose pose;
    double w, h;
    int    part[4];                     /* x, y, w, h in the layer's image */
} VrHudPiece;
int  vr_core_hud_layer_wanted(void);
unsigned vr_core_hud_pieces(VrHudPiece out[]);
int  vr_core_menu_open(void);
/* The menu's changes written now, if there are any not yet kept (as the
 * app loses the headset's focus, before it may be closed). */
void vr_core_menu_keep(void);
void vr_core_menu_view(VrMenuView *out);
/* The menu on a page, a row highlighted (sel < 0: RESUME), for the preview
 * (vr_draw_menu_preview); 0 for a page there is not. */
int  vr_core_menu_preview_view(VrMenuView *out, int page, int sel);
/* The menu's "save screenshot", once: the number to save it as, or -1. */
int  vr_core_menu_shot_pending(void);
int  vr_core_menu_take_shot(void);
int  vr_core_menu_quit(void);           /* QUIT GAME confirmed in the VR menu */
/* The pad the title reads while VR runs: the controllers, mapped. */
void vr_core_pad(uint16_t *buttons, uint8_t analog[8], int16_t sticks[4]);
/* Settings that the runtime reads. */
float vr_core_hud_distance(void);
float vr_core_hud_height_deg(void);
float vr_core_screen_distance(void);
float vr_core_screen_width_deg(void);
VrPose vr_core_body(void);              /* the body frame in tracking space */
/* Where the virtual screen is centred from (its distance ahead of this):
 * where the head looked as the screen came up. */
VrPose vr_core_screen_pose(void);
/* The VR menu's button beside the virtual screen: to its right, turned to
 * face where the screen was put from, w x h metres, lit while a hand points
 * at it. 0 when there is none (the eyes in play, the menu open). */
typedef struct { VrPose pose; float w, h; int lit; } VrScreenButton;
int  vr_core_screen_button(VrScreenButton *out);

void vr_core_frame_tick(double dt);
void vr_core_auto_gun_anchor(int hand, const float *mv_rows);
/* Single pass: the device draws multiview (runtime, once the device is
 * made), and a title frame's draws are done (runtime, each title frame:
 * last frame's near planes become the world's). */
void vr_core_set_multiview(int ok);
void vr_core_eye_frame(void);
#include "vr_engine.h"

/* ── GPU panels (src/d3d/vr_draw.c) ── */
struct RhiView;
/* The HUD target onto an image: colour kept, alpha made from coverage. */
void vr_draw_hud(struct RhiView *src, struct RhiView *dst, unsigned w, unsigned h);
/* The scope's lens (the scene's third layer in a disc, with its sight). */
void vr_draw_lens(struct RhiView *src, struct RhiView *dst, unsigned size);
/* The same disc drawn over an eye's image, w x h, its corners given in that
 * eye's clip space (x right, y up; four float4s: top left, top right,
 * bottom left, bottom right). */
/* What the beam is hidden behind: one eye's layer of the scene's depth
 * (a 2D array view), the scene's pixels for one of the eye's image, and
 * how a depth there turns back into a distance (vr_core_beam_depth). A
 * perspective projection's depth is d = a + b / w, w the distance in front
 * of the eye in the title's units: the world's (a, b), and the first-person
 * gun's where it draws into a slice of depth of its own (TimeSplitters 2:
 * every depth under gun_below is the gun's; -1, none). An occluder must be
 * nearer than the beam by its bias (title units); a pixel read as the gun's
 * nearer than gun_floor is not an occluder (the HUD's plane, drawn at a
 * depth inside the gun's slice). */
typedef struct {
    struct RhiView *depth;
    int             layer;
    float           scale_x, scale_y;
    float           world_ab[2], gun_ab[2];
    float           gun_below, gun_floor;
    float           bias_world, bias_gun;
    float           units_a_metre;
} VrBeamDepth;
/* The laser sight's beam (vr_draw.c), drawn into an eye's image at four
 * corners the runtime projected (as vr_draw_lens_eye), fading along it;
 * with `depth`, left out wherever the scene is nearer than the beam (a wall,
 * an enemy, the gun it comes out of). The corners' w is the distance in
 * front of the eye, metres. */
/* SpaceWarp's motion vectors and depth for one eye, from the scene's depth
 * (the probe's mode 2): each world pixel turned back into a point (bd's
 * mappings), moved by the head since the last frame (r: the current eye's
 * view to the previous one's, metres, three rows) and seen through the
 * previous eye's field of view (tangents l, r, u, d); the vector is now
 * minus before, x and y in the eye's normalized coordinates (y down as
 * Vulkan's, or up with flip_y), z in the depth given: 1 - 0.05 / metres.
 * The gun's slice, the HUD, the sky: no motion, far. */
typedef struct {
    VrBeamDepth bd;
    float       tan_cur[4], tan_prev[4];
    float       r[12];
    int         flip_y;
} VrSpaceWarpEye;
void vr_draw_spacewarp(struct RhiView *mv, struct RhiView *depth, unsigned w, unsigned h,
                       const VrSpaceWarpEye *eye);
void vr_draw_beam_eye(struct RhiView *dst, unsigned w, unsigned h, const float corner[16],
                      const float rgba[4], const VrBeamDepth *depth);
/* The same beam drawn into the scene's own pass at the title's present
 * (vr_rt_scene_laser): `rtv` and `dsv` the scene's colour and depth as its
 * draws bind them (every layer), w x h the part drawn into; corner: eye 0's
 * four, then eye 1's (all four the same point for an eye it is not in).
 * Hidden by the depth test, the world's mapping and bias from `depth`
 * (none when its units_a_metre is 0); the depth is not written. 0 when
 * nothing was drawn. */
int  vr_draw_beam_scene(struct RhiView *rtv, struct RhiView *dsv, unsigned w, unsigned h,
                        const float corner[32], const float rgba[4], const VrBeamDepth *depth);
/* The laser sight's beams drawn into the scene's own pass, at the title's
 * present (xbox_vr_scene_laser): vr_openxr.c, a stub elsewhere. Called for
 * every title frame, with no targets when the scene cannot take them (the
 * beams are then drawn onto the headset's images, as before). */
void vr_rt_scene_laser(struct RhiView *rtv, struct RhiView *dsv, unsigned w, unsigned h);
/* Fills `out`'s mappings, biases and units a metre (vr_core.c); 0 when
 * the beam is not to be depth tested (no world projection seen yet, or
 * vr_laser_depth 0). */
int  vr_core_beam_depth(VrBeamDepth *out);
/* The laser sight's beam in the room (vr_core.c), 0 while it is off: beam
 * 0 the gun hand's, 1 the off hand's (the second gun of a pair). */
int  vr_core_laser(int beam, VrV3 *from, VrV3 *to);
/* A round dot (the menu pointer's), at four corners as vr_draw_beam_eye:
 * the colour inside, a dark ring round it. */
void vr_draw_dot(struct RhiView *dst, unsigned w, unsigned h, const float corner[16],
                 const float rgba[4]);
/* Where the menu pointer is on the virtual screen (0..1 from its top left
 * corner), 0 when it is not shown. */
int  vr_core_pointer(float *u, float *v);
/* The comfort vignette (vr_core.c): its strength now, 0..1, and where it
 * starts and is full, as distances from the eye's centre in the image's
 * height. 0 while it is off or nothing turns or moves. */
double vr_core_vignette(double *inner, double *outer);
/* Darken an eye's image towards its edges (vr_draw.c): `centre` is where the
 * eye looks straight ahead, in the image (0..1 from its top left). */
void vr_draw_vignette(struct RhiView *dst, unsigned w, unsigned h, const float centre[2],
                      float strength, float inner, float outer);
/* (uv_x, uv_y: the share of `src` each way that holds the scope's view, from
 * its top left) */
void vr_draw_lens_eye(struct RhiView *src, struct RhiView *dst, unsigned w, unsigned h,
                      const float corner[16], float uv_x, float uv_y, int square);
/* The top-left share (uv_x, uv_y) of `src` copied over the top-left w x h
 * of `dst`, pixel for pixel when w and h are that share of src's size: the
 * scope's view out of a frame drawn straight to the headset (vr_openxr.c
 * lens_copy). 0 when it could not be drawn. */
int  vr_draw_corner(struct RhiView *src, struct RhiView *dst, unsigned w, unsigned h,
                    float uv_x, float uv_y);
/* A dot sight's red dot (vr_draw.c), at four corners as vr_draw_beam_eye: a
 * bright core with a soft glow round it, `rgba`'s alpha its strength. */
void vr_draw_sight_dot(struct RhiView *dst, unsigned w, unsigned h, const float corner[16],
                       const float rgba[4]);
/* The menu's text: faces rasterised by the platform at exactly the pixel
 * sizes asked for, packed into one coverage atlas (vr_rt_font_atlas: the
 * Android runtime through android/java/.../FontAtlas.java, Windows through
 * GDI for the menu preview; elsewhere 0, and the menu draws the overlay's
 * 8x8 font scaled). Glyph g of a face is byte g + 32 for ' '..'~', then
 * 95 the degree sign (byte 0xB0) and 96 the middle dot (0xB7). */
#define VR_FONT_FACES  20
#define VR_FONT_GLYPHS 97
typedef struct {
    int16_t x, y, w, h;                 /* its cell in the atlas */
    int16_t left, top;                  /* the cell's corner from the pen (on the baseline) */
    int32_t adv64;                      /* the advance, 64ths of a pixel */
} VrGlyph;
typedef struct {
    int     ascent, descent;            /* pixels, both positive */
    VrGlyph g[VR_FONT_GLYPHS];
} VrFace;
typedef struct {
    int      w, h;
    uint8_t *alpha;                     /* w * h, malloc'd */
    int      nfaces;
    VrFace   face[VR_FONT_FACES];
} VrFontAtlas;
int  vr_rt_font_atlas(VrFontAtlas *out, const int *px, const int *bold, int n);
/* The VR menu's updater (Updater.java): for repo "<owner>/<repo>" when
 * `press` is 1, check for a newer release (its notes kept, nothing
 * downloaded); 2, download and install it (the WHAT'S NEW window's
 * INSTALL). Then what it says now into out ("" when idle or where there is
 * no updater). */
void vr_rt_update(const char *repo, int press, char *out, size_t n);
/* What the last check found: the newer release's version into ver and the
 * notes of every release since this build into notes, both "" until then
 * (and where there is no updater). */
void vr_rt_update_notes(char *ver, size_t vn, char *notes, size_t nn);
/* Parse FontAtlas.java's answer (vr_draw.c), shared by the runtimes. */
int  vr_font_atlas_parse(VrFontAtlas *out, const uint8_t *buf, size_t len, int n);

/* The wheel, onto a square image, cleared first. */
void vr_draw_wheel(struct RhiView *dst, unsigned size, const VrWheelView *wv);
/* The size the wheel's square images would be for a menu image h pixels
 * tall: the faces are made for it, so the menu and the wheel share them. */
unsigned vr_draw_menu_scale_size(unsigned h);
/* The VR menu, onto a w x h image (VR_MENU_W x VR_MENU_H design units),
 * cleared first. */
void vr_draw_menu(struct RhiView *dst, unsigned w, unsigned h, const VrMenuView *mv);
/* The VR menu's button beside the virtual screen (vr_core_screen_button),
 * onto a w x h image, cleared first, lit or not. `size` is the image height
 * the menu's faces are made for (the menu's), so it draws with their atlas
 * and does not make another. */
void vr_draw_screen_button(struct RhiView *dst, unsigned w, unsigned h, unsigned size, int lit);
/* RECOMP_VR_MENU_PREVIEW=<folder>: once the renderer has drawn a few
 * hundred frames, every page of the menu is drawn off screen and written
 * there as BMPs (menu_<page>.bmp, and _sel for a row picked), so the menu
 * can be looked at without a headset. Called at each present. */
void vr_draw_menu_preview(void);

/* ── the title's saves (vr_saves.c, the menu's SAVES page) ── */
#define VR_SAVES_MAX 32
enum { VR_SAVES_LIVE, VR_SAVES_DELETED, VR_SAVES_BACKUPS };
typedef struct VrSave {
    char      folder[48];               /* its folder (deleted: <when>_<id>; a backup: its date) */
    char      id[16];                   /* the save's own folder name (12 hex digits) */
    char      name[40];                 /* SaveMeta.xbx's Name, ASCII */
    long long when;                     /* last written (a backup: made), seconds since 1970 */
    long long deleted;                  /* deleted: when */
    int       count;                    /* its files (a backup: its saves) */
} VrSave;
/* How an Xbox path becomes a host one (UTF-8): the kernel's rules, handed
 * over by src/hle (hle_d3d8_interp_init), since the renderer that holds
 * src/vr is linked without a kernel by the replay tool. */
typedef int (*VrSavesHostPath)(const char *xbox_path, char *out, size_t n);
void vr_saves_set_host_path(VrSavesHostPath fn);
/* While the menu holds the title (vr_openxr.c menu_pause), once a headset
 * frame on the title's thread: the title's own work for its pages
 * (xbox_vr_set_menu_tick). */
void vr_core_menu_tick(void);

/* The NETWORK page (vr_net.c), the toolkit's own among the title's rows:
 * which of those pages it is, and what it asks the menu to call -- each
 * menu frame, as the menu closes, and once vr_menu.conf's rows have been
 * read. Hooks, not calls: the page talks to the network card, which is the
 * kernel's, and this file's library (the renderer's) is linked without the
 * kernel by tools that only draw (the frame replayer). So vr_net.c is built
 * with the HLE, which has both. vr_core_menu_stored: a row's value as
 * vr_menu.conf kept it ("title_" and the label, lower case, spaces as
 * underscores), or NULL. */
#define VR_NET_PAGE 4
void vr_core_set_net_hooks(void (*tick)(void), void (*closed)(void), void (*kept)(void),
                           int (*live)(void));
/* Whether the menu, open, leaves the game running under it (vr_openxr.c,
 * "the VR menu over a game that goes on"): asked of the NETWORK page's
 * `live` hook as the menu opens, and kept until it closes. */
int vr_core_menu_live(void);
const char *vr_core_menu_stored(const char *key);
int  vr_saves_scan(void);               /* the three lists again; 0 with no hard disk */
int  vr_saves_count(int which);         /* VR_SAVES_* */
const VrSave *vr_saves_get(int which, int i);
int  vr_saves_delete(int i);            /* a save aside, to the deleted: 1 done */
int  vr_saves_undelete(int i);          /* a deleted save back: 1 done, -1 its folder in use */
int  vr_saves_backup(void);             /* all of them to a new dated backup: 1 done */
/* The logs, crash reports and settings into reports/<when>/ in the working
 * folder (the files folder on Android): the files copied back, 0 none, and
 * the folder's name in `dir`. */
int  vr_saves_collect_logs(char *dir, size_t n);
int  vr_saves_restore(int i);           /* a backup over them, after backing them up: 1 done */

/* ── the replay (src/hle/hle_d3d8_interp.c) ── */
enum { VR_PASS_EYE = 1, VR_PASS_HUD = 2 };
int  hle_d3d8_vr_frame_ready(void);
void hle_d3d8_vr_replay(int pass, int eye);

#ifdef __cplusplus
}
#endif

#endif
