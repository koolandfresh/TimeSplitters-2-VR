/*
 * vr_openxr.c -- the VR runtime on a Meta Quest: OpenXR with Vulkan
 * (vr_internal.h has the shape of a frame).
 *
 * The Khronos loader (libopenxr_loader.so, carried in the APK) is opened at
 * run time, so an APK built with this still runs on a phone, flat. Every
 * OpenXR function is fetched through xrGetInstanceProcAddr.
 *
 * The renderer's Vulkan instance and device are made by the runtime
 * (XR_KHR_vulkan_enable2, rhi_vulkan_xr.h). Each title frame then:
 *
 *   - the controllers are synced and become the pad (vr_core);
 *   - one headset frame or more is shown (the title runs at 60; at 120 Hz
 *     every title frame is shown twice, the second time from the same
 *     images, re-projected by the compositor);
 *   - in stereo the frame is drawn again for each eye from its kept draws
 *     (hle_d3d8_vr_replay) and the HUD separately, and composed as a
 *     projection layer, a head-locked HUD quad and, while open, the wheel
 *     at the hand; on the virtual screen the frame as drawn goes onto a
 *     quad in front of the player.
 *
 * Switches (recomp_config, so the settings file or RECOMP_*):
 *   vr                 auto (a Quest), 1, 0
 *   vr_refresh         the headset's rate: 72, 90, 120 (default 120)
 *   vr_title_rate      the title's frames a second at most (60; 0 as fast
 *                      as the headset takes them). An Xbox title moves its
 *                      world a tick for every frame it draws: TimeSplitters
 *                      2 drawn at 90 ran its world half as fast again. A
 *                      frame ready early shows the last one again (the
 *                      compositor turns it with the head); one that is late
 *                      is shown at once (single_pass_frame)
 *   vr_even_frames     the old name: 1 is vr_title_rate 60
 *   vr_eye_scale       of the runtime's recommended eye size (1.0)
 *   vr_rerender        draw the eyes again for every headset frame (0)
 *   vr_sw_scope        SpaceWarp mode 1 kept while a scope is up (1;
 *                      sw_frame_wanted)
 *   vr_dynres_deep     the governor's last step: resolution let below its
 *                      floor while the GPU cannot hold the period with every
 *                      light out (1; governor_frame)
 *
 * Diagnostics: a [VR] line every five seconds (headset frames, how many in
 * stereo, what the eyes cost); RECOMP_VR_DUMP=<n> writes each eye's and the
 * HUD's picture as vr_eye0_<k>.bmp, vr_eye1_<k>.bmp, vr_hud_<k>.bmp in the
 * files folder (adb pull) every n-th stereo frame, at most 8 times.
 */
#if defined(__ANDROID__)

#include <dlfcn.h>
#include <jni.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/system_properties.h>

#include "volk.h"
#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_VULKAN
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include "vr_internal.h"
#include "vr_quest_pacing.h"
#include "config/recomp_config.h"
#include "d3d/rhi.h"
#include "d3d/rhi_vulkan_xr.h"
#include "d3d/rhi_backend.h"                    /* rhi_wait_begin, rhi_wait_end */
#include "d3d/d3d8_display.h"
#include "d3d/d3d8_xbox.h"

#define LOGF(...) do { fprintf(stderr, __VA_ARGS__); fflush(stderr); } while (0)

void recomp_audio_output_wake(void);            /* src/hle/audio_output_sdl.c */
void recomp_audio_output_pause(int paused);     /* src/hle/audio_output_sdl.c */

int hle_d3d8_dump_back_buffer(const char *path);   /* src/hle/hle_d3d8_record.h */

/* ── OpenXR entry points ──────────────────────────────────────────────── */

#define XR_FUNCS(X) \
    X(xrEnumerateInstanceExtensionProperties) X(xrCreateInstance) X(xrDestroyInstance) \
    X(xrGetSystem) X(xrGetSystemProperties) X(xrEnumerateViewConfigurationViews) \
    X(xrCreateSession) X(xrDestroySession) X(xrBeginSession) X(xrEndSession) \
    X(xrRequestExitSession) X(xrPollEvent) X(xrCreateReferenceSpace) X(xrLocateSpace) \
    X(xrLocateViews) X(xrWaitFrame) X(xrBeginFrame) X(xrEndFrame) \
    X(xrEnumerateSwapchainFormats) X(xrCreateSwapchain) X(xrEnumerateSwapchainImages) \
    X(xrAcquireSwapchainImage) X(xrWaitSwapchainImage) X(xrReleaseSwapchainImage) \
    X(xrCreateActionSet) X(xrCreateAction) X(xrStringToPath) \
    X(xrSuggestInteractionProfileBindings) X(xrAttachSessionActionSets) X(xrSyncActions) \
    X(xrGetActionStateFloat) X(xrGetActionStateBoolean) X(xrGetActionStateVector2f) \
    X(xrGetActionStatePose) X(xrCreateActionSpace) X(xrApplyHapticFeedback) \
    X(xrResultToString)

#define XRF(name) static PFN_##name p_##name;
XR_FUNCS(XRF)
#undef XRF
static PFN_xrGetInstanceProcAddr        p_xrGetInstanceProcAddr;
static PFN_xrInitializeLoaderKHR        p_xrInitializeLoaderKHR;
static PFN_xrGetVulkanGraphicsRequirements2KHR p_xrGetVulkanGraphicsRequirements2KHR;
static PFN_xrCreateVulkanInstanceKHR    p_xrCreateVulkanInstanceKHR;
static PFN_xrGetVulkanGraphicsDevice2KHR p_xrGetVulkanGraphicsDevice2KHR;
static PFN_xrCreateVulkanDeviceKHR      p_xrCreateVulkanDeviceKHR;
static PFN_xrEnumerateDisplayRefreshRatesFB p_xrEnumerateDisplayRefreshRatesFB;
static PFN_xrRequestDisplayRefreshRateFB p_xrRequestDisplayRefreshRateFB;
static PFN_xrPerfSettingsSetPerformanceLevelEXT p_xrPerfSettingsSetPerformanceLevelEXT;
static PFN_xrSetColorSpaceFB            p_xrSetColorSpaceFB;

/* ── state ────────────────────────────────────────────────────────────── */

/* SC_MENU: the VR menu's panel, 1.6 times as wide as tall (VR_MENU_W x
 * VR_MENU_H; it had shared the wheel's square images). SC_LAYER: the HUD's own layer in
 * single pass (hud_layer_next), made the first time it is wanted; SC_HUD is
 * the replay's HUD panel. SC_BUTTON: the VR menu's button beside the virtual
 * screen (vr_core_screen_button), drawn again only when it lights or goes
 * out. */
enum { SC_EYE0, SC_EYE1, SC_HUD, SC_SCREEN, SC_WHEEL, SC_LENS, SC_MENU, SC_LAYER, SC_BUTTON, SC_COUNT };
#define MAX_IMAGES 8

typedef struct {
    XrSwapchain sc;
    uint32_t    w, h, count;
    RhiImage   *img[MAX_IMAGES];
    RhiView    *rtv[MAX_IMAGES];
    int         drawn;                  /* an image has been released: the layer may be shown */
} Chain;

/* Drawn straight to the headset (vr_direct, direct_next): one swap chain of
 * layered images, the scene's size and layers, that the title's stereo
 * frames are drawn into (xbox_D3D8VrSceneTarget); its layers 0 and 1 are
 * the eyes' pictures. */
#define DIRECT_LAYERS 4
typedef struct {
    Chain       c;                      /* rtv: every layer, to draw the scene to */
    uint32_t    layers, samples;        /* samples: drawn with (anti-aliasing), 1 without */
    RhiView    *layer[MAX_IMAGES][DIRECT_LAYERS];   /* each layer, a 2D view to read */
    RhiView    *eye[MAX_IMAGES][2];     /* the eyes' layers as targets (the laser, the vignette) */
    int         made;                   /* 1 made, -1 not to be (said why), 0 not tried */
    int         held;                   /* an image acquired, not yet handed back */
    uint32_t    idx;                    /* which */
    int         in;                     /* it is the scene target */
} Direct;

typedef struct {
    XrAction    action;
    int         hands;                  /* per hand (subaction paths) */
} Act;

static struct {
    int         wanted;                 /* this is a VR run */
    void       *loader;
    JavaVM     *vm;
    jobject     activity;

    XrInstance  instance;
    XrSystemId  system;
    XrSession   session;
    XrSessionState state;
    int         running, focused, exiting;
    XrSpace     play, view;
    int         has_refresh, has_perf, has_color, has_layer;
    int         has_cyl;                /* XR_KHR_composition_layer_cylinder: a curved menu */
    int         has_vk_sc_meta;         /* XR_META_vulkan_swapchain_create_info */
    int         has_fmt_list;           /* XR_KHR_vulkan_swapchain_format_list */
    /* Application SpaceWarp (XR_FB_space_warp), a probe for now
     * (RECOMP_VR_SPACEWARP_PROBE, sw_frame_wanted): the runtime makes every
     * other headset frame from motion vectors and depth the app gives with
     * its frames, and paces the app at half the display's rate. */
    int         sw_probe;               /* 0 off; 1 zero motion, far depth; 2 the head's motion from depth */
    int         sw_flip_y;              /* RECOMP_VR_SW_FLIPY: vectors' y up (GL's) instead of Vulkan's down */
    XrTime      sw_prev_time;           /* the last frame given vectors: its display time */
    int         has_sw, sw_made, sw_dead;
    unsigned    sw_scoped;              /* the report's: frames chained with a scope's lens in the eyes */
    uint32_t    sw_w, sw_h;             /* the runtime's recommended motion-vector size */
    int64_t     sw_mv_format, sw_depth_format;
    Chain       sw_mv[2], sw_depth[2];
    int         sw_ready;               /* this frame's vectors and depth drawn: chain them */
    int         sw_last;                /* the last ended frame was chained */
    unsigned    sw_chained, sw_early;   /* the report's: frames chained; early slots after one */
    unsigned    sw_novec;               /* ... eye passes of mode 2 with no vectors (no depth mapping) */
    /* The camera the last chained frame's eyes were drawn about, and the
     * title's then (sw_vectors: the camera's own motion); the report's
     * counts of eye passes given it, and of cuts (a jump: no motion). */
    VrSwCam     sw_cam_prev;
    int         sw_cam_prev_ok;
    unsigned    sw_with_cam, sw_cuts;
    double      sw_period_sum;          /* predictedDisplayPeriod summed over chained frames, ns */
    float       refresh;
    float       rates[16];              /* the display's rates */
    int         nrates;
    double      eye_scale;
    float       game_fps, game_hz;              /* last second of continuous stereo play */
    float       last_title_ms, last_wait_ms;    /* the last report's, for the menu */
    float       asked_refresh;
    VrPressure  thermal[2], compositor[2]; /* CPU, GPU */
    int         warm_cpu, warm_gpu, compositor_busy;
    int         cpu_level, gpu_level, aniso;    /* as applied (perf_apply); -1 not yet */
    /* The CPU and GPU levels on Auto (clocks_frame): the ones chosen, and
     * the window being summed (the title frames' GPU and CPU ms). */
    int         auto_cpu, auto_gpu, clk_n, clk_gn, clk_low_cpu, clk_low_gpu;
    double      clk_cpu, clk_gpu;
    unsigned    cpu_busy, gpu_busy;     /* six-bit windows of near-budget work */
    int         foveation_ok;                   /* the renderer can (rhi_vulkan_set_foveation) */
    VrAutoFoveation auto_fov;
    int         fov_set;                        /* ... asked once; then only when these change: */
    int         fov_level;
    float       fov_cx[2], fov_cy[2];
    uint32_t    layer_flags;            /* XR_FB_composition_layer_settings, on the eyes' layer */
    uint32_t    eye_w, eye_h;
    int64_t     sc_format;
    Chain       chain[SC_COUNT];
    int         direct_on;              /* vr_direct: stereo frames drawn into the headset's images */
    Direct      direct;
    int         eyes_direct;            /* the eyes shown are the direct chain's layers */
    unsigned    shown_w, shown_h;       /* ... of which this top-left part (dynamic resolution;
                                         * of each eye's own image when the frame was copied) */
    unsigned    direct_frames, copied_frames;   /* stereo title frames, for the report */
    const char *direct_why;             /* why the last copied one was copied */
    int         grade_direct;           /* vr_grade_direct: colour settings blended onto a frame
                                         * drawn straight, where they can be (no copy for them) */
    unsigned    graded_frames;          /* ... on so many frames, for the report */
    int         lens_direct;            /* vr_lens_direct: drawn straight with the scope's lens up too */
    int         lens_failed;            /* ... its image could not be made: copied as before */
    RhiImage   *lens_img;               /* the scope's view copied out of such a frame (lens_copy) */
    RhiView    *lens_rtv, *lens_srv;
    unsigned    lens_iw, lens_ih;
    unsigned    lens_frames;            /* frames drawn straight with the lens in them, for the report */
    int         next_stereo;            /* the frame drawn next is a single-pass stereo one (direct_next) */
    /* The HUD's own layer (hud_layer_next): its swap chain made (1; -1
     * refused), an image held for the title's HUD draws (which), and the
     * pieces shown with the last title frame's images (bits, and where:
     * end_frame's quads). */
    int         hud_made, hud_held;
    uint32_t    hud_idx;
    unsigned    hud_shown, hud_frames;
    VrHudPiece  hud_piece[VR_HUD_PIECES];
    int         direct_ab;              /* RECOMP_VR_AB: 1 drawn straight and copied in turn, a report
                                         * each; 2 foveation under anti-aliasing on and off; 3 the
                                         * lights late and where the title asks; 4 the lights at
                                         * the present (research) and where asked */
    int         direct_ab_off;          /* ... this report's window the second kind */
    int         fdm_msaa;               /* vr_foveation_msaa: foveation under anti-aliasing too */
    /* The laser sight in the scene's own pass (vr_rt_scene_laser):
     * vr_laser_in_scene; this title frame's beams drawn there (present_
     * title_frame then draws none); title frames each way, for the report. */
    int         laser_scene, laser_in_scene;
    unsigned    laser_frames_scene, laser_frames_after;
    double      quit_at;                /* QUIT GAME: when the runtime was asked to end the session */
    double      ab_gpu_at;              /* the renderer's GPU total at the last report */
    double      ab_ms[2];               /* GPU ms in whole windows: [0] straight, [1] copied */
    unsigned    ab_n[2];                /* ... and their title frames */

    VkInstance  vk_instance;
    VkPhysicalDevice vk_pd;
    VkDevice    vk_device;
    uint32_t    qfamily, qindex;

    XrActionSet set;
    XrPath      hand_path[2];
    Act         grip, aim, trigger, squeeze, stick, click, a, b, x, y, menu, haptic;
    XrSpace     grip_space[2], aim_space[2];

    /* the frame */
    XrView      views[2];               /* single pass: the eyes the title's frame is drawn for */
    int         have_views;
    XrView      shown_views[2];         /* the eyes the frame now on the eyes' images was drawn for */
    int         menu_frame;             /* end_frame: a paused frame, the VR menu over it */
    int         lens_on;                /* the scope's lens drawn this title frame (a quad) */
    int         button_lit;             /* the screen's VR menu button as last drawn: lit or not */
    int         lens_eyes;              /* ... drawn into the eyes' pictures */
    int         dot_eyes;               /* a dot sight's dot drawn into them instead */
    uint32_t    views_next;             /* the scene's views in the frame drawn next (and being shown) */
    VrScopeView lens;
    VrPose      menu_at;                /* where the menu opened: the head, level, facing ahead */
    int         menu_audio_held;        /* a frozen level redrawn under the panel */
    int         menu_live;              /* the menu's panel is one of this title frame's pictures:
                                         * open over a game that goes on (menu_live_begin) */
    int         menu_placed;            /* ... and menu_at is set for this opening */
    /* Where the grab bar left the panel, from the head (along its right,
     * up, along its facing, level): each opening puts it there again, until
     * RECENTRE. menu_move's hand and how far along its ray it holds the bar. */
    int         menu_off_set;
    VrV3        menu_off;
    int         move_hand;
    double      move_d;
    XrTime      last_display;           /* the last headset frame's predicted display time */
    XrDuration  period;
    XrTime      predicted;              /* the time the next title frame was located for */
    double      late_ema;               /* how much later than that it is shown, ns */
    VrViews     vv;
    double      due;                    /* headset frames owed to the title */
    XrTime      title_shown;            /* when the last title frame was first shown */
    int         even;                   /* title frames held to title_rate (vr_title_rate) */
    int         title_rate;             /* vr_title_rate: the title's frames a second at most */
    XrTime      title_due;              /* when the next title frame is due on that grid */
    /* A title that paces its own world: the next headset frame is waited
     * for and begun as soon as one ends, before the title draws (the order
     * an OpenXR app keeps), and the title's frame ends it. */
    int         ahead_begun;
    XrFrameState ahead_fs;
    int         ahead_on;               /* vr_ahead: that order (0: wait after the title has drawn) */
    int         again;                  /* end_frame: the last images shown again, with their eyes */
    /* The cadence, for the 5-second report: how many headset frames after
     * the one before each title frame was shown (by its display time; [0]
     * under one, [4] four or more), the frames the title paced itself, and
     * the worst title frame and wait. */
    unsigned    cad[5], paced_frames;
    double      t_title_max, t_wait_max;
    double      title_dt;               /* this title frame's own time, s */
    float       last_gpu_ms;            /* the GPU's work for a title frame, followed (rate_frame) */
    unsigned    held_early;             /* headset frames a title frame was early for */
    int         recenter_pending;
    int         rerender;
    int         last_stereo;
    struct timespec t0;

    /* the report */
    double      report_at;
    unsigned    xr_frames, stereo_frames, title_frames, dumps, dump_every;
    double      eye_ms, eye_ms_max;
    /* where a title frame's time goes, summed over the report's frames:
     * the title's own frame (logic and its kept draws, between our calls),
     * each re-draw, the copies onto the headset's images, xrWaitFrame */
    double      t_title, t_replay[3], t_copy, t_wait, last_end;
    double      t_wait_k[2];            /* the first headset frame's wait, the others' */
    unsigned    late_skips;             /* headset frames not waited for (single_pass_frame) */
    int         skip_late;              /* vr_skip_late */
    double      late_sum;               /* single pass: shown later than located for, ns */
    unsigned    late_n;
} X;

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)(t.tv_sec - X.t0.tv_sec) + (double)(t.tv_nsec - X.t0.tv_nsec) * 1e-9;
}

static int xr_ok(XrResult r, const char *what)
{
    if (XR_SUCCEEDED(r))
        return 1;
    {
        char s[XR_MAX_RESULT_STRING_SIZE] = "";
        if (p_xrResultToString && X.instance)
            p_xrResultToString(X.instance, r, s);
        LOGF("[VR] %s failed: %s (%d)\n", what, s[0] ? s : "?", (int)r);
    }
    return 0;
}

/* ── is this a VR run ─────────────────────────────────────────────────── */

static int on_a_quest(void)
{
    char v[PROP_VALUE_MAX] = "";
    __system_property_get("ro.product.manufacturer", v);
    if (!strcasecmp(v, "oculus") || !strcasecmp(v, "meta"))
        return 1;
    __system_property_get("ro.product.brand", v);
    return !strcasecmp(v, "oculus") || !strcasecmp(v, "meta");
}

/* Which headset (vr_internal.h), from Android's own properties: they are
 * there before OpenXR is, and the eyes' size and SpaceWarp are chosen as the
 * session is made. By the model's name, then the board's code name; said
 * once, with both, so a wrong guess shows in the log. The OpenXR system's
 * name is logged beside it later ("[VR] OpenXR system:"). */
int vr_rt_device(void)
{
    static int dev = -1;
    char model[PROP_VALUE_MAX] = "", board[PROP_VALUE_MAX] = "";
    const char *e, *why = "its model";

    if (dev >= 0)
        return dev;
    __system_property_get("ro.product.model", model);
    __system_property_get("ro.product.device", board);
    e = getenv("RECOMP_VR_DEVICE");
    if (e && *e) {
        dev = !strcasecmp(e, "quest2") ? VR_DEVICE_QUEST2 :
              !strcasecmp(e, "quest3") ? VR_DEVICE_QUEST3 : VR_DEVICE_NONE;
        why = "RECOMP_VR_DEVICE";
    } else if (!on_a_quest()) {
        dev = VR_DEVICE_NONE;
        why = "not a Meta headset";
    } else if (strstr(model, "Quest 3") || !strcasecmp(board, "eureka") || !strcasecmp(board, "panther")) {
        dev = VR_DEVICE_QUEST3;         /* the Quest 3 and the 3S: the same chip */
    } else if (strstr(model, "Quest 2") || strstr(model, "Quest Pro") || !strcasecmp(model, "Quest") ||
               !strcasecmp(board, "hollywood") || !strcasecmp(board, "seacliff") ||
               !strcasecmp(board, "monterey")) {
        dev = VR_DEVICE_QUEST2;         /* and the Quest Pro: the generation before */
    } else {
        dev = VR_DEVICE_QUEST3;         /* a Meta headset newer than this code */
        why = "a Meta headset not known here, taken as the newest";
    }
    LOGF("[VR] headset: model \"%s\", board \"%s\": the %s preset is its own (%s)\n", model, board,
         dev == VR_DEVICE_QUEST2 ? "Quest 2" : dev == VR_DEVICE_QUEST3 ? "Quest 3" : "no headset's", why);
    return dev;
}

static void set_default(const char *name, const char *value)
{
    if (!getenv(name))
        setenv(name, value, 0);
}

void xbox_vr_android_early(void *jni_env, void *activity)
{
    const char *v = recomp_config_lookup("RECOMP_VR", "vr");
    JNIEnv *env = (JNIEnv *)jni_env;

    clock_gettime(CLOCK_MONOTONIC, &X.t0);
    if (v && (!strcmp(v, "0") || !strcmp(v, "off")))
        X.wanted = 0;
    else if (v && (!strcmp(v, "1") || !strcmp(v, "on")))
        X.wanted = 1;
    else
        X.wanted = on_a_quest();
    if (!X.wanted || !env || !activity) {
        X.wanted = 0;
        LOGF("[VR] not a VR run (vr = %s)\n", v ? v : "auto");
        return;
    }
    (*env)->GetJavaVM(env, &X.vm);
    X.activity = (*env)->NewGlobalRef(env, (jobject)activity);
    /* What a headset needs from the renderer, unless the player says
     * otherwise: the headset paces the frames, the picture is the console's
     * 4:3 (each eye is drawn through its own lens's field of view, so no
     * widening), and a sharper scene than a phone's. */
    set_default("RECOMP_FPS_CAP", "0");
    set_default("RECOMP_WIDESCREEN", "0");
    set_default("RECOMP_RES_SCALE", "3");
    set_default("RECOMP_FRAME_INTERP", "0");
    set_default("RECOMP_TOUCH_CONTROLS", "off");
    /* Textures seen at a grazing angle through a lens looked fuzzy with the
     * title's own filtering. On a headset with a preset of its own the
     * filter is the preset's (vr_core.c read_settings), not the
     * environment's: set here it also kept the PERFORMANCE page's kept
     * choice from ever being read back at the start (menu_store_num leaves
     * a row alone that the environment sets). */
    if (vr_rt_device() == VR_DEVICE_NONE)
        set_default("RECOMP_ANISO", "16");
    vr_core_set_enabled(1);
    LOGF("[VR] a VR run: OpenXR is tried when the renderer starts\n");
}

/* ── the loader and the instance ─────────────────────────────────────── */

static int load_loader(void)
{
    XrLoaderInitInfoAndroidKHR li = { XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR };

    X.loader = dlopen("libopenxr_loader.so", RTLD_NOW | RTLD_LOCAL);
    if (!X.loader) {
        LOGF("[VR] no OpenXR loader: %s\n", dlerror());
        return 0;
    }
    p_xrGetInstanceProcAddr = (PFN_xrGetInstanceProcAddr)dlsym(X.loader, "xrGetInstanceProcAddr");
    if (!p_xrGetInstanceProcAddr)
        return 0;
    p_xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR",
                            (PFN_xrVoidFunction *)&p_xrInitializeLoaderKHR);
    if (p_xrInitializeLoaderKHR) {
        li.applicationVM = X.vm;
        li.applicationContext = X.activity;
        if (!xr_ok(p_xrInitializeLoaderKHR((const XrLoaderInitInfoBaseHeaderKHR *)&li),
                   "xrInitializeLoaderKHR"))
            return 0;
    }
    p_xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties",
                            (PFN_xrVoidFunction *)&p_xrEnumerateInstanceExtensionProperties);
    p_xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrCreateInstance",
                            (PFN_xrVoidFunction *)&p_xrCreateInstance);
    return p_xrEnumerateInstanceExtensionProperties && p_xrCreateInstance;
}

static int has_ext(const XrExtensionProperties *e, uint32_t n, const char *name)
{
    uint32_t i;
    for (i = 0; i < n; i++)
        if (!strcmp(e[i].extensionName, name))
            return 1;
    return 0;
}

static int create_instance(void)
{
    static XrExtensionProperties ext[512];
    uint32_t n = 0, i;
    const char *want[12];
    uint32_t nw = 0;
    XrInstanceCreateInfoAndroidKHR ai = { XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR };
    XrInstanceCreateInfo ci = { XR_TYPE_INSTANCE_CREATE_INFO };
    XrSystemGetInfo sg = { XR_TYPE_SYSTEM_GET_INFO };
    XrSystemProperties sp = { XR_TYPE_SYSTEM_PROPERTIES };

    for (i = 0; i < 512; i++) {
        memset(&ext[i], 0, sizeof ext[i]);
        ext[i].type = XR_TYPE_EXTENSION_PROPERTIES;
    }
    if (!xr_ok(p_xrEnumerateInstanceExtensionProperties(NULL, 0, &n, NULL), "extension count"))
        return 0;
    if (n > 512)
        n = 512;
    if (!xr_ok(p_xrEnumerateInstanceExtensionProperties(NULL, n, &n, ext), "extensions"))
        return 0;
    if (!has_ext(ext, n, XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME)) {
        LOGF("[VR] the runtime has no %s\n", XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME);
        return 0;
    }
    want[nw++] = XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME;
    want[nw++] = XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME;
    if ((X.has_refresh = has_ext(ext, n, XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME)))
        want[nw++] = XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME;
    if ((X.has_perf = has_ext(ext, n, XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME)))
        want[nw++] = XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME;
    if ((X.has_color = has_ext(ext, n, XR_FB_COLOR_SPACE_EXTENSION_NAME)))
        want[nw++] = XR_FB_COLOR_SPACE_EXTENSION_NAME;
    /* The compositor's supersampling and sharpening of the eyes' layer (the
     * VR menu's PERFORMANCE page). */
    if ((X.has_layer = has_ext(ext, n, XR_FB_COMPOSITION_LAYER_SETTINGS_EXTENSION_NAME)))
        want[nw++] = XR_FB_COMPOSITION_LAYER_SETTINGS_EXTENSION_NAME;
    /* The VR menu's panel bent round the head (GAME page, MENU PANEL). */
    if ((X.has_cyl = has_ext(ext, n, XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME)))
        want[nw++] = XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME;
    /* Flags of our own on the runtime's images: an anti-aliased scene drawn
     * straight into them (direct_make). */
    if ((X.has_vk_sc_meta = has_ext(ext, n, XR_META_VULKAN_SWAPCHAIN_CREATE_INFO_EXTENSION_NAME)))
        want[nw++] = XR_META_VULKAN_SWAPCHAIN_CREATE_INFO_EXTENSION_NAME;
    /* The formats the runtime's sRGB images are viewed as (sRGB, and the
     * UNORM views the renderer draws through): a mutable image with no such
     * list loses its bandwidth compression on Adreno, so every pass that
     * loads or stores it goes uncompressed (swapchain_format_list). */
    if ((X.has_fmt_list = has_ext(ext, n, XR_KHR_VULKAN_SWAPCHAIN_FORMAT_LIST_EXTENSION_NAME)))
        want[nw++] = XR_KHR_VULKAN_SWAPCHAIN_FORMAT_LIST_EXTENSION_NAME;
    LOGF("[VR] swap chains: %s; %s\n",
         X.has_fmt_list ? "a list of their view formats (XR_KHR_vulkan_swapchain_format_list)"
                        : "no list of their view formats (no XR_KHR_vulkan_swapchain_format_list)",
         X.has_vk_sc_meta ? "flags of our own (XR_META_vulkan_swapchain_create_info)"
                          : "no flags of our own");
    /* Application SpaceWarp: the VR menu's SPACEWARP (PERFORMANCE page,
     * vr_spacewarp) or the research switch RECOMP_VR_SPACEWARP_PROBE, whose
     * value is the mode (1: no motion, depth far; 2: motion vectors, the
     * head's and the title camera's; 3: those with y the other way). The extension only when wanted at the start: enabling it
     * alone turns on the runtime's Phase Sync and positional timewarp. The
     * menu can turn it off and on again during the session (sw_frame_
     * wanted); turned on in a session started without it, the next start. */
    X.sw_probe = recomp_config_int("RECOMP_VR_SPACEWARP_PROBE", NULL, 0);
    X.sw_flip_y = recomp_config_int("RECOMP_VR_SW_FLIPY", NULL, 0);
    if (!X.sw_probe && vr_core_kept("RECOMP_VR_SPACEWARP", "vr_spacewarp", 0) > 0.5) {
        X.sw_probe = 1;
        LOGF("[VR] spacewarp on (the VR menu's SPACEWARP)\n");
    }
    if (X.sw_probe) {
        if ((X.has_sw = has_ext(ext, n, XR_FB_SPACE_WARP_EXTENSION_NAME)))
            want[nw++] = XR_FB_SPACE_WARP_EXTENSION_NAME;
        LOGF("[VR] spacewarp probe %d: %s offers %s%s\n", X.sw_probe, "the runtime",
             X.has_sw ? XR_FB_SPACE_WARP_EXTENSION_NAME : "no XR_FB_space_warp",
             has_ext(ext, n, "XR_EXT_frame_synthesis") ? " (and XR_EXT_frame_synthesis)" : "");
    }

    ai.applicationVM = X.vm;
    ai.applicationActivity = X.activity;
    ci.next = &ai;
    snprintf(ci.applicationInfo.applicationName, sizeof ci.applicationInfo.applicationName,
             "xboxrecomp");
    ci.applicationInfo.applicationVersion = 1;
    snprintf(ci.applicationInfo.engineName, sizeof ci.applicationInfo.engineName, "xboxrecomp");
    ci.applicationInfo.engineVersion = 1;
    ci.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 34);
    ci.enabledExtensionCount = nw;
    ci.enabledExtensionNames = want;
    if (!xr_ok(p_xrCreateInstance(&ci, &X.instance), "xrCreateInstance"))
        return 0;

#define XRF(name) p_xrGetInstanceProcAddr(X.instance, #name, (PFN_xrVoidFunction *)&p_##name);
    XR_FUNCS(XRF)
#undef XRF
#define GET(name) p_xrGetInstanceProcAddr(X.instance, #name, (PFN_xrVoidFunction *)&p_##name)
    GET(xrGetVulkanGraphicsRequirements2KHR);
    GET(xrCreateVulkanInstanceKHR);
    GET(xrGetVulkanGraphicsDevice2KHR);
    GET(xrCreateVulkanDeviceKHR);
    if (X.has_refresh) {
        GET(xrEnumerateDisplayRefreshRatesFB);
        GET(xrRequestDisplayRefreshRateFB);
    }
    if (X.has_perf)
        GET(xrPerfSettingsSetPerformanceLevelEXT);
    if (X.has_color)
        GET(xrSetColorSpaceFB);
#undef GET

    sg.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    if (!xr_ok(p_xrGetSystem(X.instance, &sg, &X.system), "xrGetSystem"))
        return 0;
    {
        XrSystemSpaceWarpPropertiesFB swp = { XR_TYPE_SYSTEM_SPACE_WARP_PROPERTIES_FB };
        if (X.has_sw)
            sp.next = &swp;
        if (XR_SUCCEEDED(p_xrGetSystemProperties(X.instance, X.system, &sp)))
            LOGF("[VR] OpenXR system: %s\n", sp.systemName);
        if (X.has_sw) {
            X.sw_w = swp.recommendedMotionVectorImageRectWidth;
            X.sw_h = swp.recommendedMotionVectorImageRectHeight;
            LOGF("[VR] spacewarp: motion vectors %ux%u recommended\n", X.sw_w, X.sw_h);
            if (X.sw_w < 16 || X.sw_h < 16)
                X.sw_dead = 1;
        }
    }

    {
        XrViewConfigurationView vc[2];
        uint32_t nv = 0;
        /* 1.2 of the recommended size is close to the Quest 3's maximum
         * (2064 x 2208), and TimeSplitters 2's scenes are light. */
        double scale = vr_core_kept("RECOMP_VR_EYE_SCALE", "vr_eye_scale", 1.2);
        memset(vc, 0, sizeof vc);
        vc[0].type = vc[1].type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
        if (!xr_ok(p_xrEnumerateViewConfigurationViews(X.instance, X.system,
                       XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &nv, vc), "eye sizes") || nv != 2)
            return 0;
        if (scale < 0.5) scale = 0.5;
        if (scale > 1.5) scale = 1.5;
        X.eye_scale = scale;
        X.eye_w = (uint32_t)(vc[0].recommendedImageRectWidth * scale);
        X.eye_h = (uint32_t)(vc[0].recommendedImageRectHeight * scale);
        if (X.eye_w > vc[0].maxImageRectWidth) X.eye_w = vc[0].maxImageRectWidth;
        if (X.eye_h > vc[0].maxImageRectHeight) X.eye_h = vc[0].maxImageRectHeight;
        X.eye_w &= ~7u;
        X.eye_h &= ~7u;
        /* Each eye's picture is drawn at its image's own size. */
        xbox_D3D8VrSceneSize(X.eye_w, X.eye_h);
        LOGF("[VR] eyes %ux%u (recommended %ux%u)\n", X.eye_w, X.eye_h,
             vc[0].recommendedImageRectWidth, vc[0].recommendedImageRectHeight);
    }
    {
        XrGraphicsRequirementsVulkan2KHR req = { XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR };
        if (!p_xrGetVulkanGraphicsRequirements2KHR ||
            !xr_ok(p_xrGetVulkanGraphicsRequirements2KHR(X.instance, X.system, &req),
                   "Vulkan requirements"))
            return 0;
        LOGF("[VR] the runtime takes Vulkan %u.%u to %u.%u\n",
             XR_VERSION_MAJOR(req.minApiVersionSupported), XR_VERSION_MINOR(req.minApiVersionSupported),
             XR_VERSION_MAJOR(req.maxApiVersionSupported), XR_VERSION_MINOR(req.maxApiVersionSupported));
    }
    return 1;
}

/* ── the renderer's Vulkan, made by the runtime ──────────────────────── */

static int hook_create_instance(void *ctx, const void *ci, void *gipa, void **out)
{
    XrVulkanInstanceCreateInfoKHR info = { XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR };
    VkInstance inst = VK_NULL_HANDLE;
    VkResult vr = VK_SUCCESS;

    (void)ctx;
    info.systemId = X.system;
    info.pfnGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)gipa;
    info.vulkanCreateInfo = (const VkInstanceCreateInfo *)ci;
    if (!xr_ok(p_xrCreateVulkanInstanceKHR(X.instance, &info, &inst, &vr), "xrCreateVulkanInstanceKHR") ||
        vr != VK_SUCCESS) {
        LOGF("[VR] vkCreateInstance through the runtime: %d\n", (int)vr);
        return -1;
    }
    X.vk_instance = inst;
    *out = inst;
    return 0;
}

static int hook_physical_device(void *ctx, void *instance, void **out)
{
    XrVulkanGraphicsDeviceGetInfoKHR gi = { XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR };
    VkPhysicalDevice pd = VK_NULL_HANDLE;

    (void)ctx;
    gi.systemId = X.system;
    gi.vulkanInstance = (VkInstance)instance;
    if (!xr_ok(p_xrGetVulkanGraphicsDevice2KHR(X.instance, &gi, &pd), "xrGetVulkanGraphicsDevice2KHR"))
        return -1;
    X.vk_pd = pd;
    *out = pd;
    return 0;
}

static int hook_create_device(void *ctx, void *pd, const void *dci, void *gipa, void **out)
{
    XrVulkanDeviceCreateInfoKHR info = { XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR };
    VkDevice dev = VK_NULL_HANDLE;
    VkResult vr = VK_SUCCESS;

    (void)ctx;
    info.systemId = X.system;
    info.pfnGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)gipa;
    info.vulkanPhysicalDevice = (VkPhysicalDevice)pd;
    info.vulkanCreateInfo = (const VkDeviceCreateInfo *)dci;
    if (!xr_ok(p_xrCreateVulkanDeviceKHR(X.instance, &info, &dev, &vr), "xrCreateVulkanDeviceKHR") ||
        vr != VK_SUCCESS) {
        LOGF("[VR] vkCreateDevice through the runtime: %d\n", (int)vr);
        return -1;
    }
    X.vk_device = dev;
    *out = dev;
    return 0;
}

static int create_session(void);
#if defined(__ANDROID__)
void android_cannot_draw(const char *why);      /* src/host/android_main.c; does not return */
#endif

static void hook_device_ready(void *ctx, void *instance, void *pd, void *device,
                              uint32_t qfamily, uint32_t qindex)
{
    (void)ctx;
    X.vk_instance = (VkInstance)instance;
    X.vk_pd = (VkPhysicalDevice)pd;
    X.vk_device = (VkDevice)device;
    X.qfamily = qfamily;
    X.qindex = qindex;
    /* Single pass needs multiview; known now, before the renderer makes its
     * scene (which is then two layers for the whole run). */
    vr_core_set_multiview(rhi_vulkan_multiview());
    LOGF("[VR] %s\n", xbox_vr_single_pass()
         ? "single pass: the title's own frame draws both eyes (multiview)"
         : rhi_vulkan_multiview() ? "the eyes are drawn again from each frame's kept draws (vr_single_pass 0)"
                                  : "the device has no multiview: the eyes are drawn again from each frame's kept draws");
    if (!create_session()) {
        LOGF("[VR] no session: nothing would reach the headset\n");
#if defined(__ANDROID__)
        android_cannot_draw("The headset's VR system did not accept the game's graphics.");
#endif
    }
}

int vr_rt_prepare_device(void)
{
    static const RhiVulkanXrHooks hooks = {
        NULL, hook_create_instance, hook_physical_device, hook_create_device, hook_device_ready
    };

    if (!X.wanted)
        return 0;
    if (!X.instance && (!load_loader() || !create_instance())) {
        LOGF("[VR] no OpenXR runtime: playing flat\n");
        X.wanted = 0;
        vr_core_set_enabled(0);
        return 0;
    }
    rhi_vulkan_set_xr_hooks(&hooks);
    rhi_thread_want(xbox_vr_render_thread());       /* the menu's RENDER THREAD */
    return 1;
}

void vr_rt_device_failed(void)
{
#if defined(__ANDROID__)
    /* A window behind an immersive activity is never seen. */
    android_cannot_draw("The game could not start its graphics on this headset.");
#endif
    rhi_vulkan_set_xr_hooks(NULL);
    X.wanted = 0;
}

int vr_rt_refresh_hz(void)
{
    return (int)(X.refresh + 0.5f);
}

/* ── the session ──────────────────────────────────────────────────────── */

static XrPath path(const char *s)
{
    XrPath p = XR_NULL_PATH;
    p_xrStringToPath(X.instance, s, &p);
    return p;
}

static void make_action(Act *a, const char *name, XrActionType type, int hands)
{
    XrActionCreateInfo ci = { XR_TYPE_ACTION_CREATE_INFO };

    snprintf(ci.actionName, sizeof ci.actionName, "%s", name);
    snprintf(ci.localizedActionName, sizeof ci.localizedActionName, "%s", name);
    ci.actionType = type;
    if (hands) {
        ci.countSubactionPaths = 2;
        ci.subactionPaths = X.hand_path;
    }
    a->hands = hands;
    xr_ok(p_xrCreateAction(X.set, &ci, &a->action), name);
}

static int create_actions(void)
{
    XrActionSetCreateInfo si = { XR_TYPE_ACTION_SET_CREATE_INFO };
    XrInteractionProfileSuggestedBinding sb = { XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING };
    XrActionSuggestedBinding b[32];
    XrSessionActionSetsAttachInfo at = { XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO };
    uint32_t n = 0;
    int h;

    snprintf(si.actionSetName, sizeof si.actionSetName, "play");
    snprintf(si.localizedActionSetName, sizeof si.localizedActionSetName, "Play");
    if (!xr_ok(p_xrCreateActionSet(X.instance, &si, &X.set), "action set"))
        return 0;
    X.hand_path[0] = path("/user/hand/left");
    X.hand_path[1] = path("/user/hand/right");
    make_action(&X.grip, "grip_pose", XR_ACTION_TYPE_POSE_INPUT, 1);
    make_action(&X.aim, "aim_pose", XR_ACTION_TYPE_POSE_INPUT, 1);
    make_action(&X.trigger, "trigger", XR_ACTION_TYPE_FLOAT_INPUT, 1);
    make_action(&X.squeeze, "squeeze", XR_ACTION_TYPE_FLOAT_INPUT, 1);
    make_action(&X.stick, "thumbstick", XR_ACTION_TYPE_VECTOR2F_INPUT, 1);
    make_action(&X.click, "thumbstick_click", XR_ACTION_TYPE_BOOLEAN_INPUT, 1);
    make_action(&X.a, "a", XR_ACTION_TYPE_BOOLEAN_INPUT, 0);
    make_action(&X.b, "b", XR_ACTION_TYPE_BOOLEAN_INPUT, 0);
    make_action(&X.x, "x", XR_ACTION_TYPE_BOOLEAN_INPUT, 0);
    make_action(&X.y, "y", XR_ACTION_TYPE_BOOLEAN_INPUT, 0);
    make_action(&X.menu, "menu", XR_ACTION_TYPE_BOOLEAN_INPUT, 0);
    make_action(&X.haptic, "haptic", XR_ACTION_TYPE_VIBRATION_OUTPUT, 1);

#define BIND(act, p) do { b[n].action = (act).action; b[n].binding = path(p); n++; } while (0)
    BIND(X.grip, "/user/hand/left/input/grip/pose");
    BIND(X.grip, "/user/hand/right/input/grip/pose");
    BIND(X.aim, "/user/hand/left/input/aim/pose");
    BIND(X.aim, "/user/hand/right/input/aim/pose");
    BIND(X.trigger, "/user/hand/left/input/trigger/value");
    BIND(X.trigger, "/user/hand/right/input/trigger/value");
    BIND(X.squeeze, "/user/hand/left/input/squeeze/value");
    BIND(X.squeeze, "/user/hand/right/input/squeeze/value");
    BIND(X.stick, "/user/hand/left/input/thumbstick");
    BIND(X.stick, "/user/hand/right/input/thumbstick");
    BIND(X.click, "/user/hand/left/input/thumbstick/click");
    BIND(X.click, "/user/hand/right/input/thumbstick/click");
    BIND(X.a, "/user/hand/right/input/a/click");
    BIND(X.b, "/user/hand/right/input/b/click");
    BIND(X.x, "/user/hand/left/input/x/click");
    BIND(X.y, "/user/hand/left/input/y/click");
    BIND(X.menu, "/user/hand/left/input/menu/click");
    BIND(X.haptic, "/user/hand/left/output/haptic");
    BIND(X.haptic, "/user/hand/right/output/haptic");
#undef BIND
    sb.interactionProfile = path("/interaction_profiles/oculus/touch_controller");
    sb.countSuggestedBindings = n;
    sb.suggestedBindings = b;
    if (!xr_ok(p_xrSuggestInteractionProfileBindings(X.instance, &sb), "Touch bindings"))
        return 0;

    for (h = 0; h < 2; h++) {
        XrActionSpaceCreateInfo ai = { XR_TYPE_ACTION_SPACE_CREATE_INFO };
        ai.poseInActionSpace.orientation.w = 1.0f;
        ai.subactionPath = X.hand_path[h];
        ai.action = X.grip.action;
        xr_ok(p_xrCreateActionSpace(X.session, &ai, &X.grip_space[h]), "grip space");
        ai.action = X.aim.action;
        xr_ok(p_xrCreateActionSpace(X.session, &ai, &X.aim_space[h]), "aim space");
    }
    at.countActionSets = 1;
    at.actionSets = &X.set;
    return xr_ok(p_xrAttachSessionActionSets(X.session, &at), "attach actions");
}

/* The view formats of an sRGB swap chain drawn through UNORM views, put
 * on `ci` (before what it already chains) when the runtime takes the list:
 * with it the images can keep their bandwidth compression. `fl` must live
 * until xrCreateSwapchain returns. */
static void chain_format_list(XrSwapchainCreateInfo *ci, XrVulkanSwapchainFormatListCreateInfoKHR *fl)
{
    static const VkFormat both[2] = { VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM };

    if (!X.has_fmt_list || ci->format != VK_FORMAT_R8G8B8A8_SRGB ||
        !(ci->usageFlags & XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT))
        return;
    memset(fl, 0, sizeof *fl);
    fl->type = XR_TYPE_VULKAN_SWAPCHAIN_FORMAT_LIST_CREATE_INFO_KHR;
    fl->next = ci->next;
    fl->viewFormatCount = 2;
    fl->viewFormats = both;
    ci->next = fl;
}

/* A swap chain of a given format, its images wrapped for the renderer
 * (depth: a depth view, else a render target in `view`'s format). */
static int make_chain_as(Chain *c, uint32_t w, uint32_t h, int64_t format, XrSwapchainUsageFlags usage,
                         RhiFormat view, int depth)
{
    XrSwapchainCreateInfo ci = { XR_TYPE_SWAPCHAIN_CREATE_INFO };
    XrSwapchainImageVulkan2KHR imgs[MAX_IMAGES];
    uint32_t n = 0, i;

    ci.usageFlags = usage;
    ci.format = format;
    ci.sampleCount = 1;
    ci.width = w;
    ci.height = h;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    if (!xr_ok(p_xrCreateSwapchain(X.session, &ci, &c->sc), "swap chain"))
        return 0;
    for (i = 0; i < MAX_IMAGES; i++) {
        memset(&imgs[i], 0, sizeof imgs[i]);
        imgs[i].type = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR;
    }
    if (!xr_ok(p_xrEnumerateSwapchainImages(c->sc, MAX_IMAGES, &n,
                                            (XrSwapchainImageBaseHeader *)imgs), "swap chain images"))
        return 0;
    c->w = w;
    c->h = h;
    c->count = n;
    for (i = 0; i < n; i++) {
        c->img[i] = rhi_vulkan_wrap_image((uint64_t)(uintptr_t)imgs[i].image, (uint32_t)format, view, w, h, 1);
        c->rtv[i] = c->img[i] ? rhi_view_create(c->img[i], depth ? RHI_VIEW_DEPTH : RHI_VIEW_RENDER_TARGET,
                                                NULL) : NULL;
        if (!c->rtv[i])
            return 0;
    }
    return 1;
}

static int make_chain(Chain *c, uint32_t w, uint32_t h)
{
    XrSwapchainCreateInfo ci = { XR_TYPE_SWAPCHAIN_CREATE_INFO };
    XrVulkanSwapchainFormatListCreateInfoKHR fl;
    XrSwapchainImageVulkan2KHR imgs[MAX_IMAGES];
    uint32_t n = 0, i;

    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
                    XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT;
    ci.format = X.sc_format;
    ci.sampleCount = 1;
    ci.width = w;
    ci.height = h;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    chain_format_list(&ci, &fl);
    c->sc = XR_NULL_HANDLE;
    if (ci.next && XR_FAILED(p_xrCreateSwapchain(X.session, &ci, &c->sc))) {
        /* Refused with the list: made as before, uncompressed, never no VR. */
        LOGF("[VR] a %ux%u swap chain refused with its view formats listed: made without\n", w, h);
        ci.next = NULL;
        c->sc = XR_NULL_HANDLE;
    }
    if (!c->sc && !xr_ok(p_xrCreateSwapchain(X.session, &ci, &c->sc), "swap chain"))
        return 0;
    for (i = 0; i < MAX_IMAGES; i++) {
        memset(&imgs[i], 0, sizeof imgs[i]);
        imgs[i].type = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR;
    }
    if (!xr_ok(p_xrEnumerateSwapchainImages(c->sc, MAX_IMAGES, &n,
                                            (XrSwapchainImageBaseHeader *)imgs), "swap chain images"))
        return 0;
    c->w = w;
    c->h = h;
    c->count = n;
    for (i = 0; i < n; i++) {
        /* The image is sRGB for the compositor; the renderer writes it
         * through a UNORM view, since the title's colours are already the
         * screen's (gamma-encoded) values. */
        c->img[i] = rhi_vulkan_wrap_image((uint64_t)(uintptr_t)imgs[i].image, (uint32_t)X.sc_format,
                                          RHI_FORMAT_R8G8B8A8_UNORM, w, h, 1);
        c->rtv[i] = c->img[i] ? rhi_view_create(c->img[i], RHI_VIEW_RENDER_TARGET, NULL) : NULL;
        if (!c->rtv[i])
            return 0;
    }
    return 1;
}

static int create_session(void)
{
    XrGraphicsBindingVulkan2KHR gb = { XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR };
    XrSessionCreateInfo si = { XR_TYPE_SESSION_CREATE_INFO };
    XrReferenceSpaceCreateInfo rs = { XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    int64_t *formats;
    uint32_t nf = 0, i;

    gb.instance = X.vk_instance;
    gb.physicalDevice = X.vk_pd;
    gb.device = X.vk_device;
    gb.queueFamilyIndex = X.qfamily;
    gb.queueIndex = X.qindex;
    si.next = &gb;
    si.systemId = X.system;
    if (!xr_ok(p_xrCreateSession(X.instance, &si, &X.session), "xrCreateSession"))
        return 0;

    rs.poseInReferenceSpace.orientation.w = 1.0f;
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    if (!xr_ok(p_xrCreateReferenceSpace(X.session, &rs, &X.play), "play space"))
        return 0;
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    if (!xr_ok(p_xrCreateReferenceSpace(X.session, &rs, &X.view), "view space"))
        return 0;

    /* Ask for the count first: the Quest lists more formats than fit in
     * any small array, and a short one is refused outright. */
    if (!xr_ok(p_xrEnumerateSwapchainFormats(X.session, 0, &nf, NULL), "format count"))
        return 0;
    formats = (int64_t *)calloc(nf ? nf : 1, sizeof *formats);
    if (!formats || !xr_ok(p_xrEnumerateSwapchainFormats(X.session, nf, &nf, formats), "formats")) {
        free(formats);
        return 0;
    }
    X.sc_format = 0;
    for (i = 0; i < nf && !X.sc_format; i++)
        if (formats[i] == VK_FORMAT_R8G8B8A8_SRGB)
            X.sc_format = formats[i];
    for (i = 0; i < nf && !X.sc_format; i++)
        if (formats[i] == VK_FORMAT_R8G8B8A8_UNORM)
            X.sc_format = formats[i];
    free(formats);
    if (!X.sc_format) {
        LOGF("[VR] the runtime offers no RGBA8 swap chain\n");
        return 0;
    }
    if (!make_chain(&X.chain[SC_EYE0], X.eye_w, X.eye_h) ||
        !make_chain(&X.chain[SC_EYE1], X.eye_w, X.eye_h) ||
        !make_chain(&X.chain[SC_HUD], 1024, 768) ||
        !make_chain(&X.chain[SC_SCREEN], 1280, 960) ||
        !make_chain(&X.chain[SC_WHEEL], 1024, 1024) ||
        !make_chain(&X.chain[SC_LENS], 512, 512) ||
        !make_chain(&X.chain[SC_MENU], 2048, 1280))
        return 0;
    /* The screen's VR menu button (SB_TALL in vr_core.c is its height over
     * its width): without it there is only the two sticks, as before. */
    if (!make_chain(&X.chain[SC_BUTTON], 512, 216))
        LOGF("[VR] no image for the VR menu's button beside the screen: not shown\n");
    if (!create_actions())
        return 0;
    /* The title's colours are sRGB's (Rec.709 primaries). Without saying so
     * the Quest 3 shows them in its own default space, and they come out
     * wrong: washed out and off. */
    if (p_xrSetColorSpaceFB) {
        if (XR_SUCCEEDED(p_xrSetColorSpaceFB(X.session, XR_COLOR_SPACE_REC709_FB)))
            LOGF("[VR] colour space Rec.709\n");
        else
            LOGF("[VR] could not set the colour space to Rec.709\n");
    }
    X.rerender = recomp_config_bool("RECOMP_VR_RERENDER", "vr_rerender", 0);
    X.direct_on = recomp_config_bool("RECOMP_VR_DIRECT", "vr_direct", 1);
    X.grade_direct = recomp_config_bool("RECOMP_VR_GRADE_DIRECT", "vr_grade_direct", 1);
    X.lens_direct = recomp_config_bool("RECOMP_VR_LENS_DIRECT", "vr_lens_direct", 1);
    X.laser_scene = recomp_config_bool("RECOMP_VR_LASER_IN_SCENE", "vr_laser_in_scene", 1);
    {
        /* RECOMP_VR_AB=direct|foveation|lights_late|lights_present|scale|
         * lights_half|laser (RECOMP_VR_DIRECT_AB=1 the first): two ways in
         * turn, a 5-second report each, the GPU's time a title frame for
         * each, to compare. */
        const char *ab = recomp_config_lookup("RECOMP_VR_AB", NULL);
        X.direct_ab = ab && !strcmp(ab, "laser") ? 7
                    : ab && !strcmp(ab, "lights_half") ? 6
                    : ab && !strcmp(ab, "scale") ? 5 : ab && !strcmp(ab, "lights_present") ? 4
                    : ab && !strcmp(ab, "lights_late") ? 3 : ab && !strcmp(ab, "foveation") ? 2
                    : ab && !strcmp(ab, "direct") ? 1 : 0;
        if (!X.direct_ab && recomp_config_int("RECOMP_VR_DIRECT_AB", NULL, 0))
            X.direct_ab = 1;
    }
    X.fdm_msaa = recomp_config_bool("RECOMP_VR_FOVEATION_MSAA", "vr_foveation_msaa", 0);
    rhi_vulkan_set_foveation_msaa(X.fdm_msaa || X.direct_ab == 2);
    if (X.direct_ab == 3 || X.direct_ab == 4)
        xbox_D3D8SetLightsLate(X.direct_ab == 4 ? 2 : 1);  /* the first window's kind */
    if (X.direct_ab == 6)
        xbox_D3D8SetLightsHalf(1);
    if (X.direct_ab)
        LOGF("[VR] vr_ab: %s in turn, a 5-second report each, to compare the GPU's time\n",
             X.direct_ab == 7 ? "the laser sight in the eyes' own pass and drawn after it"
             : X.direct_ab == 6 ? "the lights at half resolution and whole"
             : X.direct_ab == 5 ? "the scene drawn whole and at dynamic resolution's floor"
             : X.direct_ab == 4 ? "the lights drawn at the present (over the HUD) and where the title asks"
             : X.direct_ab == 3 ? "the lights drawn late and where the title asks"
             : X.direct_ab == 2 ? "foveation under anti-aliasing on and off"
                                : "drawn straight to the headset and copied");
    else if (X.fdm_msaa)
        LOGF("[VR] foveation under anti-aliasing too (vr_foveation_msaa)\n");
    X.dump_every = (unsigned)recomp_config_int("RECOMP_VR_DUMP", NULL, 0);
    vr_core_set_enabled(1);
    LOGF("[VR] session made: swap chains %s, eyes %ux%u\n",
         X.sc_format == VK_FORMAT_R8G8B8A8_SRGB ? "sRGB" : "UNORM", X.eye_w, X.eye_h);
    return 1;
}

static void set_refresh(void)
{
    float rates[64];
    uint32_t n = 0, i;
    float want = (float)vr_core_kept("RECOMP_VR_REFRESH", "vr_refresh", 90), best = 0;

    X.refresh = 72.0f;
    if (!X.has_refresh || !p_xrEnumerateDisplayRefreshRatesFB)
        return;
    if (XR_FAILED(p_xrEnumerateDisplayRefreshRatesFB(X.session, 0, &n, NULL)) || n > 64 ||
        XR_FAILED(p_xrEnumerateDisplayRefreshRatesFB(X.session, n, &n, rates)))
        return;
    X.nrates = 0;
    for (i = 0; i < n; i++) {
        if (X.nrates < 16)
            X.rates[X.nrates++] = rates[i];
        if (rates[i] <= want + 0.5f && rates[i] > best)
            best = rates[i];
    }
    if (best > 0 && XR_SUCCEEDED(p_xrRequestDisplayRefreshRateFB(X.session, best)))
        X.refresh = best;
    LOGF("[VR] display at %.0f Hz\n", X.refresh);
    if (want > X.refresh + 0.5f) {
        /* The headsets' own presets are built on 120 Hz (the title's 60
         * frames a second go into it evenly); a headset that does not list
         * it has it turned off in its own settings (a Quest 2's is a
         * switch there). Said, since nothing here can turn it on. */
        char list[160];
        size_t at = 0;
        list[0] = 0;
        for (i = 0; i < (uint32_t)X.nrates && at + 8 < sizeof list; i++)
            at += (size_t)snprintf(list + at, sizeof list - at, "%s%.0f", i ? ", " : "", (double)X.rates[i]);
        LOGF("[VR] display: %.0f Hz was asked and the headset offers %s: at %.0f Hz a title frame is "
             "shown for one headset frame and for two by turns -- turn on %.0f Hz in the headset's settings\n",
             (double)want, list, (double)X.refresh, (double)want);
    }
}

static void set_performance(void)
{
    /* The levels the VR menu asks for (sustained high unless it says
     * otherwise), set by perf_apply at the next frame. */
    memset(X.thermal, 0, sizeof X.thermal);
    memset(X.compositor, 0, sizeof X.compositor);
    X.warm_cpu = X.warm_gpu = X.compositor_busy = 0;
    X.asked_refresh = X.refresh;
    X.cpu_level = X.gpu_level = -1;
    X.auto_cpu = X.auto_gpu = 2;        /* Auto starts at sustained high */
}

/* The PERFORMANCE page's choices, applied as they change (every frame's
 * input sync; nothing is done unless one did). */
static void perf_apply(void)
{
    static const XrPerfSettingsLevelEXT levels[4] = {
        XR_PERF_SETTINGS_LEVEL_POWER_SAVINGS_EXT, XR_PERF_SETTINGS_LEVEL_SUSTAINED_LOW_EXT,
        XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT, XR_PERF_SETTINGS_LEVEL_BOOST_EXT
    };
    VrPerfWants w;
    uint32_t flags = 0;
    double now = now_s();

    X.warm_cpu = vr_pressure_held(X.thermal[0], now);
    X.warm_gpu = vr_pressure_held(X.thermal[1], now);
    X.compositor_busy = vr_pressure_held(X.compositor[0], now) || vr_pressure_held(X.compositor[1], now);
    if (!X.session)
        return;
    vr_core_perf_wants(&w);
    if (X.has_refresh && p_xrRequestDisplayRefreshRateFB && w.refresh > 1.0f &&
        fabsf(w.refresh - X.refresh) > 0.5f && fabsf(w.refresh - X.asked_refresh) > 0.5f) {
        X.asked_refresh = w.refresh;
        if (XR_SUCCEEDED(p_xrRequestDisplayRefreshRateFB(X.session, w.refresh))) {
            X.refresh = w.refresh;
            LOGF("[VR] display at %.0f Hz (the VR menu)\n", X.refresh);
        }
    }
    if (X.has_perf && p_xrPerfSettingsSetPerformanceLevelEXT) {
        /* 4 is Auto: the level clocks_frame chose. */
        int cpu = vr_clock_request(w.cpu, X.auto_cpu, X.warm_cpu);
        int gpu = vr_clock_request(w.gpu, X.auto_gpu, X.warm_gpu);
        if (cpu >= 0 && cpu < 4 && cpu != X.cpu_level) {
            p_xrPerfSettingsSetPerformanceLevelEXT(X.session, XR_PERF_SETTINGS_DOMAIN_CPU_EXT,
                                                   levels[cpu]);
            X.cpu_level = cpu;
            LOGF("[VR] CPU level %d%s\n", cpu, w.cpu == 4 ? " (Auto)" : "");
        }
        if (gpu >= 0 && gpu < 4 && gpu != X.gpu_level) {
            p_xrPerfSettingsSetPerformanceLevelEXT(X.session, XR_PERF_SETTINGS_DOMAIN_GPU_EXT,
                                                   levels[gpu]);
            X.gpu_level = gpu;
            LOGF("[VR] GPU level %d%s\n", gpu, w.gpu == 4 ? " (Auto)" : "");
        }
    }
    if (w.supersample == 1) flags |= XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SUPER_SAMPLING_BIT_FB;
    if (w.supersample == 2) flags |= XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SUPER_SAMPLING_BIT_FB;
    if (w.sharpen == 3)
        w.sharpen = vr_auto_sharpen(vr_rt_dynres_scale(), X.last_stereo,
                                   X.compositor_busy || X.warm_gpu || X.warm_cpu);
    if (w.sharpen == 1)     flags |= XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SHARPENING_BIT_FB;
    if (w.sharpen == 2)     flags |= XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SHARPENING_BIT_FB;
    X.layer_flags = X.has_layer ? flags : 0;
    if (w.aniso >= 1 && w.aniso != X.aniso) {
        xbox_D3D8SetAnisotropy((UINT)w.aniso);
        X.aniso = w.aniso;
    }
    {
        /* Foveation: each eye's map centred where it looks straight ahead,
         * from its field of view (the angles from that direction). The
         * scope's layer is drawn whole.
         *
         * Told to the renderer only when it changes, like the rest of this
         * page. rhi_vulkan_set_foveation waits for the render thread to
         * finish everything queued before it, and this runs at every title
         * frame's end: told every frame, the frame's end waited for the
         * render thread once more each frame, for nothing. */
        float cx[2] = { 0.5f, 0.5f }, cy[2] = { 0.5f, 0.5f };
        int e, moved = 0;
        if (w.foveation == 4) {
            int old = X.auto_fov.level;
            if (!X.last_stereo || (w.msaa_now > 1 && !vr_rt_foveation_msaa()) ||
                vr_core_measuring() || X.direct_ab || (X.fov_set && !X.foveation_ok)) {
                memset(&X.auto_fov, 0, sizeof X.auto_fov);
            } else if (!vr_core_menu_open()) {
                double rate = xbox_vr_world_paced() ? X.refresh : X.title_rate;
                if (X.auto_fov.level == 0 && vr_core_level_heavy() && X.even &&
                    X.refresh >= 119.0f && vr_rt_dynres_scale() < 0.96f)
                    X.auto_fov.level = 1;
                vr_foveation_step(&X.auto_fov, X.last_gpu_ms, 1000.0 / (rate > 1 ? rate : 60),
                                   vr_rt_dynres_scale(), X.warm_gpu || X.compositor_busy);
            }
            w.foveation = X.auto_fov.level;
            if (old != w.foveation)
                LOGF("[VR] auto foveation %d -> %d, GPU %.2f ms, scale %.2f\n",
                     old, w.foveation, (double)X.last_gpu_ms, (double)vr_rt_dynres_scale());
        } else {
            memset(&X.auto_fov, 0, sizeof X.auto_fov);
        }
        for (e = 0; e < 2 && X.vv.valid; e++) {
            double l = X.vv.tan_l[e], r = X.vv.tan_r[e], u = X.vv.tan_u[e], d = X.vv.tan_d[e];
            if (r - l > 1e-3)
                cx[e] = (float)(-l / (r - l));
            if (u - d > 1e-3)
                cy[e] = (float)(u / (u - d));
        }
        for (e = 0; e < 2; e++)
            if (fabsf(cx[e] - X.fov_cx[e]) > 1e-4f || fabsf(cy[e] - X.fov_cy[e]) > 1e-4f)
                moved = 1;
        if (!X.fov_set || w.foveation != X.fov_level || moved) {
            X.foveation_ok = rhi_vulkan_set_foveation(w.foveation, cx, cy, 2);
            X.fov_set = 1;
            X.fov_level = w.foveation;
            memcpy(X.fov_cx, cx, sizeof cx);
            memcpy(X.fov_cy, cy, sizeof cy);
        }
    }
}

int vr_rt_foveation_ok(void)
{
    return X.foveation_ok;
}

int vr_rt_spacewarp_ready(void)
{
    return X.has_sw && !X.sw_dead;
}

int vr_rt_menu_curves(void)
{
    return X.has_cyl;
}

int vr_rt_foveation_msaa(void)
{
    return X.fdm_msaa || (X.direct_ab == 2 && !X.direct_ab_off);
}

/* The menu's text (vr_internal.h): FontAtlas.build, through the activity's
 * class loader (a thread attached from native code sees only the system's
 * classes through FindClass). Called once, on the render thread. */
int vr_rt_font_atlas(VrFontAtlas *out, const int *px, const int *bold, int n)
{
    JNIEnv *env = NULL;
    int attached = 0, ok = 0;
    jclass act_cls, loader_cls, cls = NULL;
    jobject loader = NULL;
    jstring name;
    jmethodID get_loader, load_class, build;
    jintArray js, jb;
    jbyteArray res;

    if (!X.vm || !X.activity || n <= 0 || n > VR_FONT_FACES)
        return 0;
    if ((*X.vm)->GetEnv(X.vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) {
        if ((*X.vm)->AttachCurrentThread(X.vm, &env, NULL) != JNI_OK)
            return 0;
        attached = 1;
    }
    (*env)->PushLocalFrame(env, 16);
    act_cls = (*env)->GetObjectClass(env, X.activity);
    get_loader = (*env)->GetMethodID(env, act_cls, "getClassLoader", "()Ljava/lang/ClassLoader;");
    if (get_loader)
        loader = (*env)->CallObjectMethod(env, X.activity, get_loader);
    loader_cls = loader ? (*env)->FindClass(env, "java/lang/ClassLoader") : NULL;
    load_class = loader_cls ? (*env)->GetMethodID(env, loader_cls, "loadClass",
                                                  "(Ljava/lang/String;)Ljava/lang/Class;") : NULL;
    name = (*env)->NewStringUTF(env, "org.xboxrecomp.app.FontAtlas");
    if (load_class)
        cls = (jclass)(*env)->CallObjectMethod(env, loader, load_class, name);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        cls = NULL;
    }
    build = cls ? (*env)->GetStaticMethodID(env, cls, "build", "([I[II)[B") : NULL;
    if (build) {
        jint s[VR_FONT_FACES], b[VR_FONT_FACES];
        int i;
        for (i = 0; i < n; i++) {
            s[i] = px[i];
            b[i] = bold[i];
        }
        js = (*env)->NewIntArray(env, n);
        jb = (*env)->NewIntArray(env, n);
        (*env)->SetIntArrayRegion(env, js, 0, n, s);
        (*env)->SetIntArrayRegion(env, jb, 0, n, b);
        res = (jbyteArray)(*env)->CallStaticObjectMethod(env, cls, build, js, jb, (jint)1024);
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionDescribe(env);
            (*env)->ExceptionClear(env);
            res = NULL;
        }
        if (res) {
            jsize len = (*env)->GetArrayLength(env, res);
            jbyte *p = (*env)->GetByteArrayElements(env, res, NULL);
            if (p) {
                ok = vr_font_atlas_parse(out, (const uint8_t *)p, (size_t)len, n);
                (*env)->ReleaseByteArrayElements(env, res, p, JNI_ABORT);
            }
        }
    } else if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
    }
    (*env)->PopLocalFrame(env, NULL);
    if (attached)
        (*X.vm)->DetachCurrentThread(X.vm);
    LOGF("[VR] menu font: %s\n", ok ? "the system's" : "not made, the 8x8 one instead");
    return ok;
}

/* The menu's updater (vr_internal.h): Updater's press, pressInstall,
 * status, notes and latest, found once through the activity's class loader
 * as FontAtlas is. The updater does its work on a thread of its own. */
static jclass g_upd_cls;
static jmethodID g_upd_notes, g_upd_latest;

void vr_rt_update(const char *repo, int press, char *out, size_t n)
{
    static jclass cls;
    static jmethodID m_press, m_install, m_status;
    static int tried;
    JNIEnv *env = NULL;
    int attached = 0;

    if (n)
        out[0] = 0;
    if (!X.vm || !X.activity || (tried && !cls))
        return;
    if ((*X.vm)->GetEnv(X.vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) {
        if ((*X.vm)->AttachCurrentThread(X.vm, &env, NULL) != JNI_OK)
            return;
        attached = 1;
    }
    (*env)->PushLocalFrame(env, 16);
    if (!tried) {
        jclass act_cls = (*env)->GetObjectClass(env, X.activity);
        jmethodID get_loader = (*env)->GetMethodID(env, act_cls, "getClassLoader", "()Ljava/lang/ClassLoader;");
        jobject loader = get_loader ? (*env)->CallObjectMethod(env, X.activity, get_loader) : NULL;
        jclass loader_cls = loader ? (*env)->FindClass(env, "java/lang/ClassLoader") : NULL;
        jmethodID load_class = loader_cls ? (*env)->GetMethodID(env, loader_cls, "loadClass",
                                                                "(Ljava/lang/String;)Ljava/lang/Class;") : NULL;
        jobject c = NULL;

        tried = 1;
        if (load_class && !(*env)->ExceptionCheck(env))
            c = (*env)->CallObjectMethod(env, loader, load_class,
                                         (*env)->NewStringUTF(env, "org.xboxrecomp.app.Updater"));
        if (c && !(*env)->ExceptionCheck(env))
            m_press = (*env)->GetStaticMethodID(env, (jclass)c, "press", "(Ljava/lang/String;)V");
        if (m_press && !(*env)->ExceptionCheck(env))
            m_install = (*env)->GetStaticMethodID(env, (jclass)c, "pressInstall", "(Ljava/lang/String;)V");
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
            m_install = NULL;           /* an older Updater: the row's press only */
        }
        if (m_press && !(*env)->ExceptionCheck(env))
            m_status = (*env)->GetStaticMethodID(env, (jclass)c, "status", "()Ljava/lang/String;");
        if (m_status && !(*env)->ExceptionCheck(env))
            cls = (jclass)(*env)->NewGlobalRef(env, c);
        if ((*env)->ExceptionCheck(env))
            (*env)->ExceptionClear(env);
        if (cls) {
            /* notes and latest: an older Updater has neither (no window). */
            g_upd_notes = (*env)->GetStaticMethodID(env, cls, "notes", "()Ljava/lang/String;");
            if ((*env)->ExceptionCheck(env)) {
                (*env)->ExceptionClear(env);
                g_upd_notes = NULL;
            }
            g_upd_latest = (*env)->GetStaticMethodID(env, cls, "latest", "()Ljava/lang/String;");
            if ((*env)->ExceptionCheck(env)) {
                (*env)->ExceptionClear(env);
                g_upd_latest = NULL;
            }
            g_upd_cls = cls;
        }
        LOGF("[VR] updater: %s\n", cls ? "ready" : "not found");
    }
    if (cls) {
        jstring s;

        if (press && repo)
            (*env)->CallStaticVoidMethod(env, cls, press == 2 && m_install ? m_install : m_press,
                                         (*env)->NewStringUTF(env, repo));
        if ((*env)->ExceptionCheck(env))
            (*env)->ExceptionClear(env);
        s = (jstring)(*env)->CallStaticObjectMethod(env, cls, m_status);
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
            s = NULL;
        }
        if (s) {
            const char *u = (*env)->GetStringUTFChars(env, s, NULL);

            if (u) {
                snprintf(out, n, "%s", u);
                (*env)->ReleaseStringUTFChars(env, s, u);
            }
        }
    }
    (*env)->PopLocalFrame(env, NULL);
    if (attached)
        (*X.vm)->DetachCurrentThread(X.vm);
}

/* A static String method of Updater's into out ("" if none). */
static void upd_string(JNIEnv *env, jmethodID m, char *out, size_t n)
{
    jstring s;

    if (n)
        out[0] = 0;
    if (!m || !n)
        return;
    s = (jstring)(*env)->CallStaticObjectMethod(env, g_upd_cls, m);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        return;
    }
    if (s) {
        const char *u = (*env)->GetStringUTFChars(env, s, NULL);
        if (u) {
            snprintf(out, n, "%s", u);
            (*env)->ReleaseStringUTFChars(env, s, u);
        }
    }
}

void vr_rt_update_notes(char *ver, size_t vn, char *notes, size_t nn)
{
    JNIEnv *env = NULL;
    int attached = 0;

    if (vn)
        ver[0] = 0;
    if (nn)
        notes[0] = 0;
    if (!X.vm || !g_upd_cls)
        return;                         /* vr_rt_update finds the class first */
    if ((*X.vm)->GetEnv(X.vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) {
        if ((*X.vm)->AttachCurrentThread(X.vm, &env, NULL) != JNI_OK)
            return;
        attached = 1;
    }
    (*env)->PushLocalFrame(env, 16);
    upd_string(env, g_upd_latest, ver, vn);
    upd_string(env, g_upd_notes, notes, nn);
    (*env)->PopLocalFrame(env, NULL);
    if (attached)
        (*X.vm)->DetachCurrentThread(X.vm);
}

void vr_rt_perf(VrPerf *out)
{
    int i;

    memset(out, 0, sizeof *out);
    out->game_fps = X.game_fps;
    out->game_hz = X.game_hz;
    out->title_ms = X.last_title_ms;
    out->wait_ms = X.last_wait_ms;
    out->refresh = X.refresh;
    out->eye_scale = (float)X.eye_scale;
    out->eye_w = X.eye_w;
    out->eye_h = X.eye_h;
    out->nrates = X.nrates;
    for (i = 0; i < X.nrates && i < 16; i++)
        out->rates[i] = X.rates[i];
    out->has_perf = X.has_perf;
    out->has_layer = X.has_layer;
    out->gpu_ms = X.last_gpu_ms;
    out->title_frame_ms = (float)(X.title_dt * 1000.0);
    out->cpu_now = X.cpu_level;
    out->gpu_now = X.gpu_level;
}

static void poll_events(void)
{
    XrEventDataBuffer ev;

    for (;;) {
        memset(&ev, 0, sizeof ev);
        ev.type = XR_TYPE_EVENT_DATA_BUFFER;
        if (p_xrPollEvent(X.instance, &ev) != XR_SUCCESS)
            break;
        switch (ev.type) {
        case XR_TYPE_EVENT_DATA_DISPLAY_REFRESH_RATE_CHANGED_FB: {
            const XrEventDataDisplayRefreshRateChangedFB *r = (const XrEventDataDisplayRefreshRateChangedFB *)&ev;
            if (r->toDisplayRefreshRate > 1.0f && fabsf(r->toDisplayRefreshRate - X.refresh) > 0.5f) {
                X.refresh = r->toDisplayRefreshRate;
                X.title_due = 0;
                LOGF("[VR] runtime changed display to %.0f Hz\n", X.refresh);
            }
            break;
        }
        case XR_TYPE_EVENT_DATA_PERF_SETTINGS_EXT: {
            const XrEventDataPerfSettingsEXT *p = (const XrEventDataPerfSettingsEXT *)&ev;
            int gpu = p->domain == XR_PERF_SETTINGS_DOMAIN_GPU_EXT;
            int warning = p->toLevel != XR_PERF_SETTINGS_NOTIF_LEVEL_NORMAL_EXT;
            if (!gpu && p->domain != XR_PERF_SETTINGS_DOMAIN_CPU_EXT)
                break;
            if (p->subDomain == XR_PERF_SETTINGS_SUB_DOMAIN_THERMAL_EXT)
                vr_pressure_event(&X.thermal[gpu], warning, now_s(), 20.0);
            else if (p->subDomain == XR_PERF_SETTINGS_SUB_DOMAIN_COMPOSITING_EXT)
                vr_pressure_event(&X.compositor[gpu], warning, now_s(), 5.0);
            else
                break;
            LOGF("[VR] %s %s notification %d\n", gpu ? "GPU" : "CPU",
                 p->subDomain == XR_PERF_SETTINGS_SUB_DOMAIN_THERMAL_EXT ? "thermal" : "compositor",
                 (int)p->toLevel);
            break;
        }
        case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
            const XrEventDataSessionStateChanged *s = (const XrEventDataSessionStateChanged *)&ev;
            X.state = s->state;
            LOGF("[VR] session state %d\n", (int)s->state);
            if (s->state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo bi = { XR_TYPE_SESSION_BEGIN_INFO };
                bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                if (xr_ok(p_xrBeginSession(X.session, &bi), "xrBeginSession")) {
                    X.running = 1;
                    set_refresh();
                    set_performance();
                }
            } else if (s->state == XR_SESSION_STATE_STOPPING) {
                p_xrEndSession(X.session);
                X.running = 0;
                X.ahead_begun = 0;
            } else if (s->state == XR_SESSION_STATE_EXITING ||
                       s->state == XR_SESSION_STATE_LOSS_PENDING) {
                X.running = 0;
                X.exiting = 1;
            }
            {
                int was = X.focused;
                X.focused = s->state == XR_SESSION_STATE_FOCUSED;
                if (was && !X.focused)
                    vr_core_menu_keep();    /* the menu's changes, before the app may be closed */
            }
            if (X.focused)
                recomp_audio_output_wake();
            break;
        }
        case XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING:
            X.recenter_pending = 1;
            break;
        case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
            X.exiting = 1;
            break;
        default:
            break;
        }
    }
    vr_core_set_active(X.running);
}

/* ── input ────────────────────────────────────────────────────────────── */

static float get_float(Act *a, int h)
{
    XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO };
    XrActionStateFloat st = { XR_TYPE_ACTION_STATE_FLOAT };
    gi.action = a->action;
    gi.subactionPath = a->hands ? X.hand_path[h] : XR_NULL_PATH;
    return XR_SUCCEEDED(p_xrGetActionStateFloat(X.session, &gi, &st)) && st.isActive
           ? st.currentState : 0.0f;
}

static int get_bool(Act *a, int h)
{
    XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO };
    XrActionStateBoolean st = { XR_TYPE_ACTION_STATE_BOOLEAN };
    gi.action = a->action;
    gi.subactionPath = a->hands ? X.hand_path[h] : XR_NULL_PATH;
    return XR_SUCCEEDED(p_xrGetActionStateBoolean(X.session, &gi, &st)) && st.isActive &&
           st.currentState;
}

static void sync_input(void)
{
    XrActiveActionSet as = { X.set, XR_NULL_PATH };
    XrActionsSyncInfo si = { XR_TYPE_ACTIONS_SYNC_INFO };
    VrControls c;
    int h;

    perf_apply();

    memset(&c, 0, sizeof c);
    si.countActiveActionSets = 1;
    si.activeActionSets = &as;
    if (X.focused && XR_SUCCEEDED(p_xrSyncActions(X.session, &si))) {
        for (h = 0; h < 2; h++) {
            XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO };
            XrActionStateVector2f st = { XR_TYPE_ACTION_STATE_VECTOR2F };
            c.trigger[h] = get_float(&X.trigger, h);
            c.squeeze[h] = get_float(&X.squeeze, h);
            c.stick_click[h] = get_bool(&X.click, h);
            gi.action = X.stick.action;
            gi.subactionPath = X.hand_path[h];
            if (XR_SUCCEEDED(p_xrGetActionStateVector2f(X.session, &gi, &st)) && st.isActive) {
                c.stick_x[h] = st.currentState.x;
                c.stick_y[h] = st.currentState.y;
                c.active[h] = 1;
            }
        }
        c.a = get_bool(&X.a, 1);
        c.b = get_bool(&X.b, 1);
        c.x = get_bool(&X.x, 0);
        c.y = get_bool(&X.y, 0);
        c.menu = get_bool(&X.menu, 0);
    }
    vr_core_set_controls(&c, now_s());
}

static void play_haptics(void)
{
    int h;

    for (h = 0; h < 2; h++) {
        float amp, sec, freq;
        if (vr_core_take_haptic(h, &amp, &sec, &freq)) {
            XrHapticActionInfo hi = { XR_TYPE_HAPTIC_ACTION_INFO };
            XrHapticVibration v = { XR_TYPE_HAPTIC_VIBRATION };
            hi.action = X.haptic.action;
            hi.subactionPath = X.hand_path[h];
            v.amplitude = amp;
            v.duration = (XrDuration)(sec * 1e9);
            v.frequency = freq > 0 ? freq : XR_FREQUENCY_UNSPECIFIED;
            p_xrApplyHapticFeedback(X.session, &hi, (const XrHapticBaseHeader *)&v);
        }
    }
}

/* ── poses ────────────────────────────────────────────────────────────── */

static VrPose from_xr(XrPosef p)
{
    VrPose r;
    r.q.x = p.orientation.x; r.q.y = p.orientation.y; r.q.z = p.orientation.z; r.q.w = p.orientation.w;
    r.p.x = p.position.x; r.p.y = p.position.y; r.p.z = p.position.z;
    return r;
}

static XrPosef to_xr(VrPose p)
{
    XrPosef r;
    r.orientation.x = (float)p.q.x; r.orientation.y = (float)p.q.y;
    r.orientation.z = (float)p.q.z; r.orientation.w = (float)p.q.w;
    r.position.x = (float)p.p.x; r.position.y = (float)p.p.y; r.position.z = (float)p.p.z;
    return r;
}

static int locate(XrSpace s, XrTime t, VrPose *out)
{
    XrSpaceLocation l = { XR_TYPE_SPACE_LOCATION };
    if (XR_FAILED(p_xrLocateSpace(s, X.play, t, &l)))
        return 0;
    if ((l.locationFlags & (XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT)) !=
        (XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT))
        return 0;
    *out = from_xr(l.pose);
    return 1;
}

static void locate_all(XrTime t)
{
    XrViewLocateInfo li = { XR_TYPE_VIEW_LOCATE_INFO };
    XrViewState vs = { XR_TYPE_VIEW_STATE };
    uint32_t n = 0;
    int e, h;

    memset(&X.vv, 0, sizeof X.vv);
    X.views[0].type = X.views[1].type = XR_TYPE_VIEW;
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = t;
    li.space = X.play;
    if (XR_FAILED(p_xrLocateViews(X.session, &li, &vs, 2, &n, X.views)) || n != 2 ||
        !(vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) {
        vr_core_set_views(&X.vv);
        return;
    }
    for (e = 0; e < 2; e++) {
        X.vv.eye[e] = from_xr(X.views[e].pose);
        X.vv.tan_l[e] = tan(X.views[e].fov.angleLeft);
        X.vv.tan_r[e] = tan(X.views[e].fov.angleRight);
        X.vv.tan_u[e] = tan(X.views[e].fov.angleUp);
        X.vv.tan_d[e] = tan(X.views[e].fov.angleDown);
    }
    {
        /* Once: each eye's field of view, for sizing what a title culls for
         * (a title's VIEW WIDTH needs to cover both eyes, and a margin for
         * the head's turn while a frame is drawn). */
        static int said;
        if (!said++)
            LOGF("[VR] the eyes' field of view (degrees, left right up down): "
                 "left eye %.1f %.1f %.1f %.1f, right eye %.1f %.1f %.1f %.1f\n",
                 X.views[0].fov.angleLeft * 57.29578f, X.views[0].fov.angleRight * 57.29578f,
                 X.views[0].fov.angleUp * 57.29578f, X.views[0].fov.angleDown * 57.29578f,
                 X.views[1].fov.angleLeft * 57.29578f, X.views[1].fov.angleRight * 57.29578f,
                 X.views[1].fov.angleUp * 57.29578f, X.views[1].fov.angleDown * 57.29578f);
    }
    X.vv.valid = locate(X.view, t, &X.vv.head);
    for (h = 0; h < 2; h++)
        X.vv.hand_valid[h] = locate(X.grip_space[h], t, &X.vv.grip[h]) &&
                             locate(X.aim_space[h], t, &X.vv.aim[h]);
    vr_core_set_views(&X.vv);
    if (X.recenter_pending && X.vv.valid) {
        X.recenter_pending = 0;
        /* The eyes before were in the old space: the next frame's SpaceWarp
         * vectors none (sw_vectors). */
        X.sw_prev_time = 0;
        vr_core_recenter();
    }
}

/* ── drawing into the swap chains ─────────────────────────────────────── */

/* Single pass: a title frame is located for the time it is expected on the
 * headset, before it is drawn. */
static XrTime next_display_time(void)
{
    /* Held to the title's rate, the next title frame is shown at the first
     * headset frame from half a period before it is due, or later
     * (late_ema follows by how much). */
    if (X.even && X.title_due > 0 && X.period > 0) {
        XrTime t = X.last_display + X.period;
        while (t < X.title_due - X.period / 2)
            t += X.period;
        return t + (XrDuration)X.late_ema;
    }
    return X.last_display + X.period + (XrDuration)X.late_ema;
}

static RhiView *chain_acquire(Chain *c, uint32_t *index)
{
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };

    if (!c->sc || XR_FAILED(p_xrAcquireSwapchainImage(c->sc, &ai, index)))
        return NULL;
    wi.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(p_xrWaitSwapchainImage(c->sc, &wi)))
        return NULL;
    rhi_vulkan_external_acquired(c->img[*index]);
    return c->rtv[*index];
}

static void chain_release(Chain *c, uint32_t index)
{
    XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };

    rhi_vulkan_external_release(c->img[index]);
    p_xrReleaseSwapchainImage(c->sc, &ri);
    c->drawn = 1;
}

/* The scene target as it is now (a slot's, between Begin and End) onto an
 * image, stretched to fill it. */
static void resolve_scene(RhiView *dst, uint32_t w, uint32_t h)
{
    UINT sw, sh;
    RhiView *src = xbox_D3D8VrSceneView(&sw, &sh);
    D3D8DisplayFit fit;

    if (!src)
        return;
    fit.x = 0;
    fit.y = 0;
    fit.w = w;
    fit.h = h;
    d3d8_display_resolve(src, sw, sh, dst, fit);
}

static int dump_now(void)
{
    return X.dump_every && X.dumps < 8 && X.stereo_frames % X.dump_every == 0;
}

static void dump(const char *what)
{
    char path[64];
    snprintf(path, sizeof path, "vr_%s_%u.bmp", what, X.dumps);
    if (hle_d3d8_dump_back_buffer(path) == 0)
        LOGF("[VR] wrote %s\n", path);
}

static void draw_eyes(void)
{
    int e, dumping = dump_now();
    uint32_t idx;
    RhiView *dst;
    double t0 = now_s(), ms;

    for (e = 0; e < 2; e++) {
        double a, b;
        if (!xbox_D3D8VrTargetBegin(e))
            return;
        a = now_s();
        hle_d3d8_vr_replay(VR_PASS_EYE, e);
        b = now_s();
        X.t_replay[e] += b - a;
        if (dumping)
            dump(e ? "eye1" : "eye0");
        if ((dst = chain_acquire(&X.chain[SC_EYE0 + e], &idx)) != NULL) {
            resolve_scene(dst, X.chain[SC_EYE0 + e].w, X.chain[SC_EYE0 + e].h);
            chain_release(&X.chain[SC_EYE0 + e], idx);
        }
        xbox_D3D8VrTargetEnd();
        X.t_copy += now_s() - b;
    }
    if (xbox_D3D8VrTargetBegin(2)) {
        UINT sw, sh;
        RhiView *src;
        double a = now_s(), b;
        xbox_D3D8VrClearScene();
        hle_d3d8_vr_replay(VR_PASS_HUD, 0);
        b = now_s();
        X.t_replay[2] += b - a;
        if (dumping)
            dump("hud");
        src = xbox_D3D8VrSceneView(&sw, &sh);
        if (src && (dst = chain_acquire(&X.chain[SC_HUD], &idx)) != NULL) {
            vr_draw_hud(src, dst, X.chain[SC_HUD].w, X.chain[SC_HUD].h);
            chain_release(&X.chain[SC_HUD], idx);
        }
        xbox_D3D8VrTargetEnd();
        X.t_copy += now_s() - b;
    }
    if (dumping)
        X.dumps++;
    X.stereo_frames++;
    ms = (now_s() - t0) * 1000.0;
    X.eye_ms += ms;
    if (ms > X.eye_ms_max)
        X.eye_ms_max = ms;
}

/* -- full rate, or an even 60 (xbox_vr_full_rate_holds) ------------------
 *
 * A title that paces its own world is shown as soon as each frame is ready
 * (xbox_vr_set_world_paced). Where a frame's work fits the headset's
 * period that is a frame every headset frame. Where it does not quite, the
 * frames come one and two headset frames apart by turns, and everything
 * that moves judders: worse to look at than an even 60, each frame shown
 * for two headset frames and turned with the head by the compositor. So
 * the title asks, once a frame it could draw at the full rate, whether to:
 *
 *   yes while most frames keep the rate -- of the last 64 shown, by their
 *   display times, `keep` in a hundred or more a headset frame after the
 *   one before (vr_auto_keep, 70);
 *   no from when fewer do, until a held frame's work -- the CPU's from one
 *   frame's end to the next but for the waiting, the GPU's -- has fitted
 *   the headset's period with room to spare for `need` frames in a row
 *   (90: a second and a half). A return that did not last ten seconds
 *   doubles `need`, up to half a minute's frames; one that did puts it
 *   back.
 *
 * Only where the held rate divides the display's (60 in 120 Hz): there is
 * nothing even to fall back to otherwise, and the answer is always yes.
 * vr_auto_rate 0: always yes. */
#define RATE_RING   64
#define RATE_NEED   90
#define RATE_NEED_MOST 1800
#define RATE_LASTED 1200    /* frames at the full rate: ten seconds at 120 Hz */
static struct {
    int      read, on, keep;    /* vr_auto_rate, vr_auto_keep */
    int      full;              /* the answer */
    int      asked;             /* asked since the last title frame */
    int      auto_on;           /* ... and at the last one: the title leaves the rate to this (Auto) */
    int      returned;          /* at the full rate by a return from the even one */
    unsigned char ring[RATE_RING];
    int      rn, ri, r1;        /* the ring: how many, where next, how many a headset frame apart */
    int      good, need;        /* held frames that would fit, in a row; how many it takes */
    unsigned run;               /* frames since the answer last changed */
    double   gpu_total;         /* the renderer's GPU time at the last title frame */
    double   cpu_ms, gpu_ms;    /* a title frame's work, followed */
    unsigned to_even, to_full, n_full, n_even;      /* for the report */
} G;
static int rate_falls_back(void);
/* A title drawing at the display's own rate (it paces its world itself)
 * that has no even rate it will fall back to by itself: the display's rate
 * does not hold 60 evenly (72, 90 Hz), or the player chose the full rate
 * outright (the title does not ask xbox_vr_full_rate_holds). There a
 * frame's budget is the display's period, and it is dynamic resolution and
 * the clocks that hold it -- at first nothing did: dynamic resolution
 * never stepped down for a title not held to its own rate, and the clocks
 * judged a 90 Hz frame against 16.7 ms. */
static int rate_defended(void)
{
    return X.title_rate > 0 && X.refresh > 1.0f && xbox_vr_world_paced() && !rate_falls_back();
}

/* ── Dynamic resolution (DYNAMIC RESOLUTION, the PERFORMANCE page) ──
 *
 * The scene drawn into a smaller part of its images when the GPU falls
 * behind the title's frame, larger again when it has room
 * (xbox_D3D8SetSceneActive; the headset shows the part, imageRect, over
 * the same field of view). Each title frame's GPU time is read as soon as
 * it is done (rhi_vulkan_gpu_frames, a frame or so late), paired with the
 * scale it was drawn at, and turned into what it would have cost whole:
 * cost(s) = f + (1 - f) s^2, f the share that does not shrink (vertices,
 * the lights' fixed work). Down fast (a frame over 0.93 of the title's
 * period: up to two steps at once; over 0.86, followed, two frames in a
 * row: one), up slowly (0.75 a step up would fit, after 45 frames, longer
 * after a step that had to come back). Held whole in the VR menu, on the
 * virtual screen, under MEASURE SETTINGS and the direct and foveation
 * A/Bs. Levels 1 .. 0.85 of each side by default (vr_dynres_min, down to
 * 0.75).
 *
 * A frame copied onto the headset's images (direct_not: a colour grade or
 * the title's gamma ramp, the scope's lens, vr_direct 0) takes a part as
 * one drawn straight does (dynres_on_copies, vr_dynres_copies 0 for the
 * old way). Before that a copied frame was held whole, and a player with
 * CONTRAST one step off its middle had every frame copied: 2.8 ms more of
 * the GPU a frame and nothing but the lights' governor to give any back (a
 * Quest 3: 0 steps in 8 minutes, 30 of 101 reports over the target). */
#define DR_N 6
static const float k_dr_scale[DR_N] = { 1.00f, 0.95f, 0.90f, 0.85f, 0.80f, 0.75f };
static struct {
    int      read, said;
    float    min_scale, target, fixed_cost, fixed_scale;
    int      floor;                     /* the deepest level allowed (the governor may lower it) */
    int      heavy_entry;               /* first scalable stereo frame after loading */
    int      base_floor;                /* ... as vr_dynres_min sets it */
    int      level;                     /* drawn at when not held */
    float    drawn;                     /* the scale the next title frame is drawn at */
    struct { float s; int ok; } q[32];  /* title frames shown, their GPU time not read yet */
    unsigned qh, qn;
    double   fast, slow, last60[60];    /* GPU ms as at the whole size */
    int      n60, i60, have, over, clear_samples;
    float    tail[60];                  /* GPU ms as drawn, the last 60 timed (governor_tail) */
    int      ntail, itail;
    int      forgot;                    /* the frame shown before the VR menu: timed with it */
    unsigned frame, last_change, last_up, last_down, last_panic, cool_until, up_wait;
    unsigned downs, ups, panics, held, counted, window_frames;   /* for the report */
    double   scale_sum;
    float    scale_min, raw[300];
    unsigned nraw;
    int      window_scaled;             /* a frame of this report's window drawn smaller */
    int      defended;                  /* holding the display's period (rate_defended), as last said */
    int      with_sw;                   /* vr_dynres_sw: at work under SpaceWarp's vectors too */
    int      on_copies;                 /* vr_dynres_copies: at work on a frame that is copied too */
    int      held_now;                  /* held whole for the next frame (the governor asks) */
} D;

static double dr_cost(double s)
{
    return D.fixed_cost + (1.0 - D.fixed_cost) * s * s;
}

/* The governor's GPU time as at the whole size, so the two do not play
 * against each other. */
static double dynres_whole_ms(double gpu)
{
    return D.read && D.drawn < 0.999f ? gpu / dr_cost(D.drawn) : gpu;
}

float vr_rt_dynres_scale(void)
{
    return D.read ? D.drawn : 1.0f;
}

static void dynres_read(void)
{
    const char *v;
    int i;

    if (D.read)
        return;
    D.read = 1;
    /* 0.85 by default, with dynamic resolution on by default: soft only
     * where a level is heavy, never blocky (0.75 can be asked for). 0.75 was
     * tried as the default (Ice Station with every bot) and bought nothing
     * measurable: it sat there, and the GPU's time followed what was drawn,
     * not the pixels (895 draws a title frame 10.9 ms at 1.00, 932 draws
     * 13.2 ms at 0.74). */
    D.min_scale = (float)recomp_config_float("RECOMP_VR_DYNRES_MIN", "vr_dynres_min", 0.85);
    if (!(D.min_scale >= 0.6f && D.min_scale <= 1.0f))
        D.min_scale = 0.85f;
    /* 0: 0.8 of the title's period (13.3 ms at 60), room for the
     * compositor's work and SpaceWarp's frame on the same GPU. */
    D.target = (float)recomp_config_float("RECOMP_VR_DYNRES_TARGET", "vr_dynres_target", 0.0);
    D.with_sw = recomp_config_bool("RECOMP_VR_DYNRES_SW", "vr_dynres_sw", 1);
    D.on_copies = recomp_config_bool("RECOMP_VR_DYNRES_COPIES", "vr_dynres_copies", 1);
    D.fixed_cost = (float)recomp_config_float("RECOMP_VR_DYNRES_FIXED", "vr_dynres_fixed", 0.3);
    if (!(D.fixed_cost >= 0.0f && D.fixed_cost <= 0.9f))
        D.fixed_cost = 0.3f;
    v = recomp_config_lookup("RECOMP_VR_SCENE_SCALE", NULL);   /* research: one scale, no control */
    D.fixed_scale = v && *v ? (float)atof(v) : 0.0f;
    if (!(D.fixed_scale >= 0.5f && D.fixed_scale <= 1.0f))
        D.fixed_scale = 0.0f;
    for (i = 0; i < DR_N; i++)
        if (k_dr_scale[i] >= D.min_scale - 1e-4f)
            D.floor = i;
    D.base_floor = D.floor;
    D.up_wait = 45;
    D.drawn = 1.0f;
    D.scale_min = 1.0f;
}

/* The VR menu's frames and the like are no title frame's: their GPU time
 * is read and dropped, and the frames waiting for theirs forgotten. */
static void dynres_forget(void)
{
    dynres_read();
    rhi_vulkan_gpu_frames_reset();
    D.qn = 0;
    D.clear_samples = 0;
    D.forgot = 1;
}

/* 1 when the scene is the size of each eye's own image: a copied frame's
 * part then goes onto the same part of the eye's image pixel for pixel
 * (present_title_frame) and the headset shows that part, as it shows a
 * part drawn straight. Not with supersampling, where the copy is the
 * filter that brings the scene down to the eye's size. */
static int scene_eye_sized(void)
{
    UINT w = 0, h = 0;
    int layers = 0, samples = 0;

    return xbox_D3D8VrSceneShape(&w, &h, &layers, &samples) && w && h &&
           w == X.chain[SC_EYE0].w && h == X.chain[SC_EYE0].h &&
           w == X.chain[SC_EYE1].w && h == X.chain[SC_EYE1].h;
}

/* The frame drawn next is copied, and may be drawn into a part all the
 * same (the block above). */
static int dynres_on_copies(void)
{
    return D.on_copies && X.next_stereo && !X.direct.in && scene_eye_sized();
}

/* Once a title frame, after direct_next (which says whether the next is
 * drawn straight to the headset): the scale the next one is drawn at. */
static void dynres_frame(void)
{
    double ms[16], budget, T, t_hi, t_lo, t_panic, m60 = 0.0;
    int n, i, held, panic = 0, fixed, defended;
    float want;
    UINT W = 0, H = 0, w, h;
    int layers = 0, samples = 0;
    const char *why = NULL;

    dynres_read();
    D.frame++;
    fixed = X.direct_ab == 5 || D.fixed_scale > 0.0f;
    if (D.forgot) {
        D.forgot = 0;               /* its time went with the menu's */
    } else {
        /* The frame just shown: drawn at D.drawn; timed if in stereo, and
         * drawn straight or copied with a part allowed (D.held_now is still
         * what was decided for it, a call ago; the copy is in its time,
         * rhi_vulkan_gpu_frames: what a copied frame costs is what has to
         * fit). A copied frame that was held whole -- the first after the
         * virtual screen, a supersampled one -- is not timed, as before. */
        unsigned k = (D.qh + D.qn) % 32u;
        D.q[k].s = D.drawn;
        D.q[k].ok = X.last_stereo && (X.eyes_direct || (D.on_copies && !D.held_now));
        if (D.qn < 32)
            D.qn++;
        else
            D.qh = (D.qh + 1) % 32u;
    }
    budget = X.title_rate > 0 ? 1000.0 / X.title_rate : 1000.0 / 60.0;
    T = D.target > 1.0f ? D.target : 0.80 * budget;
    defended = rate_defended();
    if (defended) {
        /* (vr_dynres_target is a held title's, in ms: not used here.) */
        budget = 1000.0 / (double)X.refresh;
        T = 0.80 * budget;
    }
    if (X.warm_gpu && (defended || D.target <= 1.0f))
        T = 0.74 * budget;
    if (defended != D.defended) {
        D.defended = defended;
        LOGF("[VR] dynamic resolution: %s\n", defended
             ? "the title draws at the display's own rate with no even rate to fall back to: it now "
               "holds the display's period"
             : "back to the title's own period");
    }
    t_hi = T + 0.06 * budget;
    t_lo = T - 0.05 * budget;
    t_panic = T + 0.13 * budget;
    /* Allow the front end to settle before a driver cache snapshot.
     * A tracked pause still draws the level and must stay responsive. */
    static unsigned screen_frames;
    if (X.last_stereo || vr_core_menu_open())
        screen_frames = 0;
    else if (++screen_frames == 60) {
        rhi_vulkan_cache_checkpoint();
        screen_frames = 0;
    }
    n = rhi_vulkan_gpu_frames(ms, 16);
    for (i = 0; i < n && D.qn; i++) {
        float s = D.q[D.qh].s;
        int ok = D.q[D.qh].ok;
        double g1;
        D.qh = (D.qh + 1) % 32u;
        D.qn--;
        if (!ok || !(ms[i] > 0.0)) {
            D.clear_samples = 0;
            continue;
        }
        g1 = ms[i] / dr_cost(s);
        D.clear_samples = vr_clear_samples(D.clear_samples, g1, T,
                                           X.warm_cpu || X.warm_gpu || X.compositor_busy);
        if (!D.have) {
            D.fast = D.slow = g1;
            D.have = 1;
        }
        D.fast += (g1 - D.fast) * 0.35;
        D.slow += (g1 - D.slow) * 0.08;
        D.last60[D.i60] = g1;
        D.i60 = (D.i60 + 1) % 60;
        if (D.n60 < 60)
            D.n60++;
        if (D.nraw < 300)
            D.raw[D.nraw++] = (float)ms[i];
        D.tail[D.itail] = (float)ms[i];
        D.itail = (D.itail + 1) % 60;
        if (D.ntail < 60)
            D.ntail++;
        D.counted++;
        /* Judged at the level drawn now: a sample from a larger scale a
         * frame or two back does not start a second step down. */
        if (g1 * dr_cost(k_dr_scale[D.level]) >= t_panic)
            panic = 1;
        D.over = D.fast * dr_cost(k_dr_scale[D.level]) > t_hi ? D.over + 1 : 0;
    }
    for (i = 0; i < D.n60; i++)
        if (D.last60[i] > m60)
            m60 = D.last60[i];

    if (D.level > D.floor)
        D.level = D.floor;              /* the governor raised the floor again */
    held = !(vr_core_dynres() || fixed) || !X.last_stereo || !(X.direct.in || dynres_on_copies()) ||
           vr_menu_needs_full_scene(vr_core_menu_open(), xbox_vr_menu_redrawing(),
                                    vr_core_menu_shot_pending()) ||
           vr_core_measuring() || X.direct_ab == 1 || X.direct_ab == 2 ||
           /* SpaceWarp's vectors: made over the part drawn (sw_vectors);
            * vr_dynres_sw 0 holds the frame whole, as before. */
           (X.sw_probe && vr_core_spacewarp() >= 2 && !D.with_sw);
    if (held || fixed || !n || X.warm_cpu || X.warm_gpu || X.compositor_busy)
        D.clear_samples = 0;
    D.held_now = held;
    if (held) {
        want = 1.0f;
        if (vr_core_dynres() || fixed)
            D.held++;
    } else if (fixed) {
        want = X.direct_ab == 5 ? (X.direct_ab_off ? k_dr_scale[D.floor] : 1.0f) : D.fixed_scale;
    } else {
        /* Held to the title's rate (not world-paced), or drawn at the
         * display's with nothing else to hold it (rate_defended). */
        int lvl = D.level, even = X.even || defended;
        if (D.heavy_entry) {
            D.heavy_entry = 0;
            lvl = vr_entry_level(lvl, D.floor, X.even, X.refresh);
            if (lvl != D.level)
                why = "heavy level entry";
        }
        if (D.have && lvl == D.level) {
            if (even && panic && lvl < D.floor && D.frame - D.last_panic >= 2) {
                /* As far down as the worst of the last second fits, two
                 * steps at most. */
                int k = lvl + 1;
                while (k < D.floor && k < lvl + 2 && m60 * dr_cost(k_dr_scale[k]) > T)
                    k++;
                lvl = k;
                D.panics++;
                D.last_panic = D.frame;
                why = "a frame over";
            } else if (even && D.over >= 2 && lvl < D.floor && D.frame >= D.cool_until) {
                lvl++;
                D.over = 0;
                why = "over";
            } else if (even && lvl > 0 && D.clear_samples >= 24 && D.slow < t_lo &&
                       D.frame - D.last_change >= 20 &&
                       (!D.last_up || D.last_down < D.last_up || D.frame - D.last_up >= 120)) {
                lvl--;
                why = "clear at full size";
            } else if (lvl > 0 && D.frame - D.last_change >= D.up_wait &&
                       (!even || (D.slow * dr_cost(k_dr_scale[lvl - 1]) < t_lo &&
                                  m60 * dr_cost(k_dr_scale[lvl - 1]) < t_hi))) {
                lvl--;
                why = even ? "room" : "not held to the title's rate";
            }
        }
        if (lvl != D.level) {
            if (lvl > D.level) {
                D.downs++;
                D.cool_until = D.frame + 4;
                /* Down again soon after a step up: the next up waits longer. */
                if (D.last_up && D.frame - D.last_up < 120 && D.up_wait < 720)
                    D.up_wait *= 2;
                D.last_down = D.frame;
            } else {
                D.ups++;
                D.last_up = D.frame;
            }
            if (D.downs + D.ups <= 50 || (D.downs + D.ups) % 50 == 0)
                LOGF("[VR] dynamic resolution: %.2f -> %.2f at title frame %u (%s: GPU as whole %.1f ms "
                     "now, %.1f followed, %.1f at most in the last 60; target %.1f of %.1f)\n",
                     (double)k_dr_scale[D.level], (double)k_dr_scale[lvl], D.frame, why ? why : "-",
                     D.have ? D.last60[(D.i60 + 59) % 60] : 0.0, D.fast, m60, T, budget);
            D.clear_samples = 0;
            D.level = lvl;
            D.last_change = D.frame;
        }
        if (D.frame - D.last_down >= 600)
            D.up_wait = 45;
        want = k_dr_scale[D.level];
    }
    if (!xbox_D3D8VrSceneShape(&W, &H, &layers, &samples) || !W || !H)
        return;
    w = want >= 0.999f ? 0 : ((UINT)((float)W * want) & ~15u);
    h = want >= 0.999f ? 0 : ((UINT)((float)H * want) & ~15u);
    xbox_D3D8SetSceneActive(w, h);
    D.drawn = w ? (float)w / (float)W : 1.0f;
    if ((vr_core_dynres() || fixed) && !D.said++)
        LOGF("[VR] dynamic resolution: %s, %ux%u down to %.2f (%ux%u), aiming for %.1f ms a title "
             "frame of %.1f, %.0f%% of the GPU's work taken as fixed\n",
             fixed ? (X.direct_ab == 5 ? "A/B, whole and the floor in turn" : "one scale (RECOMP_VR_SCENE_SCALE)")
                   : "on (vr_dynres)", W, H, (double)k_dr_scale[D.floor],
             (UINT)((float)W * k_dr_scale[D.floor]) & ~15u, (UINT)((float)H * k_dr_scale[D.floor]) & ~15u,
             T, budget, (double)D.fixed_cost * 100.0);
    D.scale_sum += D.drawn;
    D.window_frames++;
    if (D.drawn < D.scale_min)
        D.scale_min = D.drawn;
    if (D.drawn < 0.999f)
        D.window_scaled = 1;
}

static int dr_cmp(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return x < y ? -1 : x > y;
}

/* Every report (5 s): what it did. */
/* CPU and GPU levels on Auto (the PERFORMANCE page's 4): clocks that follow
 * the load, since the game held a steady 60 at high clocks using half the
 * budget. Summed over two seconds of title frames in stereo: a level up when
 * they ran near the budget, a level down after ten seconds with room to
 * spare, never below Low. The GPU by its time for a title frame (dynamic
 * resolution's, at the size drawn), up past 0.75 of the title's period --
 * before dynamic resolution steps down, past 0.86 -- and down under 0.50;
 * the CPU by the title's own time a frame, up past 0.70, down under 0.45.
 * Lowered clocks lengthen both, so each settles where it has room. Held
 * while the VR menu is open, measuring, or on the virtual screen. */
static void clocks_frame(void)
{
    VrPerfWants w;
    double budget = X.title_rate > 0 ? 1000.0 / X.title_rate : 1000.0 / 60.0, gpu, cpu;

    /* A title drawing at the display's own rate has the display's period
     * for a frame, not its held rate's (90 Hz: 11.1 ms, not 16.7). */
    if (xbox_vr_world_paced() && X.refresh > 1.0f)
        budget = 1000.0 / (double)X.refresh;
    vr_core_perf_wants(&w);
    if (!X.has_perf)
        return;
    if ((w.cpu != 4 && w.gpu != 4) || !X.last_stereo || vr_core_menu_open() || vr_core_measuring()) {
        X.clk_n = X.clk_gn = 0;
        X.clk_cpu = X.clk_gpu = 0.0;
        X.cpu_busy = X.gpu_busy = 0;
        return;
    }
    /* A sudden change of scene can spend two seconds waiting for the
     * 120-frame average. At 120 Hz catch short bursts too, including
     * busy simulation ticks interleaved with cheap redraws. */
    cpu = X.title_dt * 1000.0;
    gpu = D.have ? D.fast * dr_cost(k_dr_scale[D.level]) : 0.0;
    int fast = X.refresh >= 119.0f;
    X.cpu_busy = w.cpu != 4 || X.auto_cpu >= 3 || X.warm_cpu ? 0 :
                 vr_busy_window(X.cpu_busy, cpu, budget);
    X.gpu_busy = w.gpu != 4 || X.auto_gpu >= 3 || X.warm_gpu ? 0 :
                 vr_busy_window(X.gpu_busy, gpu, budget);
    int raise_cpu = fast ? vr_busy_burst(X.cpu_busy) : X.cpu_busy == 63;
    int raise_gpu = fast ? vr_busy_burst(X.gpu_busy) : X.gpu_busy == 63;
    if (raise_cpu || raise_gpu) {
        if (raise_cpu) {
            X.auto_cpu++;
            X.clk_low_cpu = 0;
        }
        if (raise_gpu) {
            X.auto_gpu++;
            X.clk_low_gpu = 0;
        }
        LOGF("[VR] clocks: early Auto step to CPU %d, GPU %d (%.1f and %.1f ms of %.1f)\n",
             X.auto_cpu, X.auto_gpu, cpu, gpu, budget);
        X.cpu_busy = X.gpu_busy = 0;
        X.clk_n = X.clk_gn = 0;
        X.clk_cpu = X.clk_gpu = 0.0;
        return;
    }
    if (D.have) {
        X.clk_gpu += D.slow * dr_cost(k_dr_scale[D.level]);
        X.clk_gn++;
    }
    X.clk_cpu += cpu;
    if (++X.clk_n < 120)
        return;
    gpu = X.clk_gn ? X.clk_gpu / X.clk_gn : 0.0;
    cpu = X.clk_cpu / X.clk_n;
    X.clk_n = X.clk_gn = 0;
    X.clk_cpu = X.clk_gpu = 0.0;
    if (w.gpu == 4 && gpu > 0.0) {
        if (gpu > 0.75 * budget && X.auto_gpu < 3) {
            X.auto_gpu++;
            X.clk_low_gpu = 0;
            LOGF("[VR] clocks: GPU up to %d (%.1f ms a title frame of %.1f)\n", X.auto_gpu, gpu, budget);
        } else if (gpu < 0.50 * budget) {
            if (++X.clk_low_gpu >= 5 && X.auto_gpu > 1) {
                X.auto_gpu--;
                X.clk_low_gpu = 0;
                LOGF("[VR] clocks: GPU down to %d (%.1f ms a title frame of %.1f)\n", X.auto_gpu, gpu, budget);
            }
        } else {
            X.clk_low_gpu = 0;
        }
    }
    if (w.cpu == 4) {
        if (cpu > 0.70 * budget && X.auto_cpu < 3) {
            X.auto_cpu++;
            X.clk_low_cpu = 0;
            LOGF("[VR] clocks: CPU up to %d (the title %.1f ms a frame of %.1f)\n", X.auto_cpu, cpu, budget);
        } else if (vr_cpu_can_lower(X.auto_cpu, X.refresh, cpu, budget, X.warm_cpu)) {
            if (++X.clk_low_cpu >= 5 && X.auto_cpu > 1) {
                X.auto_cpu--;
                X.clk_low_cpu = 0;
                LOGF("[VR] clocks: CPU down to %d (the title %.1f ms a frame of %.1f)\n", X.auto_cpu, cpu, budget);
            }
        } else {
            X.clk_low_cpu = 0;
        }
    }
}

static void dynres_report(void)
{
    if (D.read && D.window_frames && (vr_core_dynres() || D.fixed_scale > 0.0f || X.direct_ab == 5)) {
        float p50 = 0.0f, p90 = 0.0f, most = 0.0f;
        if (D.nraw) {
            qsort(D.raw, D.nraw, sizeof D.raw[0], dr_cmp);
            p50 = D.raw[D.nraw / 2];
            p90 = D.raw[(D.nraw * 9) / 10];
            most = D.raw[D.nraw - 1];
        }
        LOGF("[VR] dynamic resolution: now %.2f, mean %.2f, least %.2f; down %u (%u at once), up %u; "
             "GPU a title frame %.1f / %.1f / %.1f ms (half, 9 in 10, most; %u timed), as whole "
             "%.1f followed; %u frames held whole; up waits %u frames\n",
             (double)D.drawn, D.scale_sum / D.window_frames, (double)D.scale_min, D.downs, D.panics, D.ups,
             (double)p50, (double)p90, (double)most, D.counted, D.fast, D.held, D.up_wait);
    }
    D.downs = D.ups = D.panics = D.held = D.counted = D.window_frames = 0;
    D.nraw = 0;
    D.scale_sum = 0.0;
    D.scale_min = D.drawn;
    D.window_scaled = 0;
}

static RhiView *lens_copy(UINT pw, UINT ph, float *u, float *v);   /* below, with direct_next */

/* -- the lights' governor ---------------------------------------------
 *
 * The 120 Hz mode has to hold steady. That mode is the title's 60 frames a
 * second in a 120 Hz display with SpaceWarp between them, and a title frame
 * the GPU finishes late is a frame shown late: in the headset one in eleven
 * was, nearly all of them the GPU's (Siberia: 13.6 ms a frame at the whole
 * size, one in ten over 20.6).
 * Dynamic resolution is the first answer, but its floor is 0.85 of each
 * side (about a fifth of the GPU's time), and it is held whole with
 * SpaceWarp's vectors, a scope or a colour grade. So, past it: while a
 * title frame's GPU work stays over what dynamic resolution aims for with
 * resolution able to do no more, the dearest light still on is left out
 * (vr_core_shed_next: shadows, ambient occlusion, pools; last, the glows
 * are drawn at half the size rather than left out), and each comes
 * back, the last out first, after ten seconds with room to spare at the
 * whole size -- twice as long after a return that did not last twenty
 * seconds, up to two minutes. The rows of the PERFORMANCE page stay as set
 * ("off for now" beside one that is out). Only for a title held to its own
 * rate (Steady 60, the 120 Hz mode's): one drawn at the display's rate is
 * as often short of CPU as of GPU, where lights left out would buy nothing.
 * vr_governor 0 (RECOMP_VR_GOVERNOR) turns it off. The GPU's time here is
 * all of a title frame's (rate_frame's, followed over ten frames or so), so
 * it is there for a copied frame too. A level loaded (xbox_vr_new_level)
 * puts every light back and starts over.
 *
 * Past every light (so that Siberia holds a steady 60): with anti-aliasing
 * 2x, Siberia's GPU took 16-18 ms a title frame at the floor with every
 * light the governor can take out already out, and the level ran at 49-58
 * frames a second for a minute. Then, while a title frame's GPU work stays
 * over the period on average or for six of the last 60 samples,
 * dynamic resolution is let down a step below its
 * floor (0.85 -> 0.80 -> 0.75), and the floor goes back up a step after ten
 * seconds with resolution back at or above it. Off with vr_dynres_deep 0
 * (RECOMP_VR_DYNRES_DEEP). */
#define GV_OVER    12       /* title frames over, in a row, before a light goes */
#define GV_SETTLE  40       /* ... and since the last change (the time followed has caught up) */
#define GV_WAIT    600      /* frames with room before one comes back: ten seconds */
#define GV_WAIT_MOST 7200
#define GV_LASTED  1200     /* a return that lasted: the wait goes back to GV_WAIT */
static struct {
    int      read, on;
    int      shed;                      /* VR_SHED_ bits, out now */
    int      order[4], n;               /* ... in the order they went */
    unsigned frame, over, room, last_change, last_back, wait;
    unsigned outs, backs;               /* for the report */
    unsigned levels;                    /* vr_core_levels, as last seen */
    double   gpu;                       /* a title frame's GPU work, followed once more (below) */
    int      deep_on;                   /* vr_dynres_deep */
    int      deep;                      /* steps resolution's floor is let down now */
    unsigned over_period, deep_room;    /* frames in a row over the whole period; back at the floor */
} GV;

/* Resolution's floor back where vr_dynres_min puts it. */
static void governor_floor_back(const char *why)
{
    if (GV.deep && D.read) {
        LOGF("[VR] governor: resolution's floor back to %.2f (%s)\n",
             (double)k_dr_scale[D.base_floor], why);
        D.floor = D.base_floor;
    }
    GV.deep = 0;
    GV.over_period = GV.deep_room = 0;
}

static const char *gv_name(int bit)
{
    return bit == VR_SHED_SHADOWS ? "light shadows" : bit == VR_SHED_AO ? "ambient occlusion" :
           bit == VR_SHED_POOLS ? "light pools" : "light glows at the whole size";
}

static void governor_clear(const char *why)
{
    if (GV.shed) {
        LOGF("[VR] governor: every light back (%s)\n", why);
        GV.shed = 0;
        GV.n = 0;
        vr_core_set_shed(0);
    }
    governor_floor_back(why);
    GV.over = GV.room = 0;
}

/* Once a title frame, after dynres_frame. */
static void governor_frame(void)
{
    double budget, T, gpu = G.gpu_ms;
    int stuck, next, tail = 0, missed = 0, i;

    if (!GV.read) {
        GV.read = 1;
        GV.on = recomp_config_bool("RECOMP_VR_GOVERNOR", "vr_governor", 1);
        GV.deep_on = recomp_config_bool("RECOMP_VR_DYNRES_DEEP", "vr_dynres_deep", 1);
        GV.wait = GV_WAIT;
        LOGF("[VR] governor: %s\n", GV.on ? "on (vr_governor): lights are left out while the GPU cannot "
                                             "hold the title's frames, and come back when it can"
                                           : "off (vr_governor 0)");
    }
    GV.frame++;
    /* Another level: every light back, and the waits as at the start. What
     * one level needed says nothing of the next (Siberia's floodlights left
     * Aztec's few lights out for the rest of a session, since a light comes
     * back only with resolution whole and room to spare). A heavy level
     * leaves them out again within a few seconds. */
    {
        unsigned last, levels = vr_core_levels(&last);
        if (levels != GV.levels) {
            char why[48];
            GV.levels = levels;
            snprintf(why, sizeof why, "level %u loaded", last);
            governor_clear(why);
            GV.wait = GV_WAIT;
            GV.last_back = 0;
            GV.last_change = GV.frame;
            GV.gpu = 0.0;
            X.cpu_busy = X.gpu_busy = 0;
            D.ntail = D.itail = D.over = D.clear_samples = 0;
            D.n60 = D.i60 = D.have = 0;
            D.heavy_entry = GV.on && vr_core_level_heavy() && vr_core_dynres() &&
                            !vr_core_measuring() && !X.direct_ab && !D.fixed_scale;
            D.last_up = 0;
            D.up_wait = 45;
            if (X.auto_cpu < 2)
                X.auto_cpu = 2;
            X.clk_low_cpu = 0;
            /* A heavy level (xbox_vr_heavy_level; Siberia was choppy from its
             * start, before any movement): every light that could go out is
             * out from its first frame, rather than on and taken out one at a
             * time over its first seconds (12 frames over and 40 settling
             * each), which were the late ones. Each comes back as usual,
             * after GV_WAIT frames with room. */
            if (GV.on && vr_core_level_heavy()) {
                int next;
                while (GV.n < 4 && (next = vr_core_shed_next(GV.shed)) != 0) {
                    GV.shed |= next;
                    GV.order[GV.n++] = next;
                    GV.outs++;
                }
                if (GV.shed) {
                    vr_core_set_shed(GV.shed);
                    LOGF("[VR] governor: level %u is heavy: it starts with%s%s%s%s off for now\n", last,
                         GV.shed & VR_SHED_SHADOWS ? " light shadows" : "",
                         GV.shed & VR_SHED_AO ? " ambient occlusion" : "",
                         GV.shed & VR_SHED_POOLS ? " light pools" : "",
                         GV.shed & VR_SHED_GLOWS ? " light glows at the whole size" : "");
                }
            }
            /* A heavy level's GPU clock up a step from its start (Auto):
             * from sustained high it rose only after two seconds near the
             * budget, and Siberia ran at level 2 for its first 25 s (the
             * headset's log). It comes down after ten seconds with room in
             * play, as before. */
            if (GV.on && vr_core_level_heavy() && X.auto_gpu < 3) {
                X.auto_gpu = 3;
                X.clk_low_gpu = 0;
                X.clk_n = X.clk_gn = 0;
                X.clk_cpu = X.clk_gpu = 0.0;
                LOGF("[VR] clocks: GPU up to 3 for the heavy level's start (level %u loaded)\n", last);
            }
        }
    }
    if (!GV.on || vr_core_measuring() || X.direct_ab) {
        governor_clear(!GV.on ? "the governor is off" : "measuring");
        return;
    }
    /* Only a frame of play counts: in stereo, the menu closed. What is
     * out stays out meanwhile (the front end, a cutscene, the pause). */
    if (!X.last_stereo || vr_core_menu_open() || !(gpu > 0.0)) {
        GV.over = GV.room = GV.over_period = 0;
        GV.gpu = 0.0;
        return;
    }
    if (!X.even || X.title_rate <= 0) {
        governor_clear("the title is not held to a rate of its own");
        GV.gpu = 0.0;
        return;
    }
    /* rate_frame's time is the GPU's since the title frame before, as its
     * timings are read back: a frame late, and now and then none one frame
     * and two the next, so followed as it is it swings about the truth.
     * Followed once more, a count of frames in a row over means it. */
    if (!(GV.gpu > 0.0))
        GV.gpu = gpu;
    GV.gpu += (gpu - GV.gpu) * 0.2;
    gpu = GV.gpu;
    budget = 1000.0 / X.title_rate;
    T = D.target > 1.0f ? D.target : (X.warm_gpu ? 0.74 : 0.80) * budget;
    /* Resolution can do no more: off, held whole, or at its floor. */
    stuck = !vr_core_dynres() || D.held_now || D.level >= D.floor;
    /* The slow frames as well as the mean: Siberia outdoors sat at
     * 13.3-15.6 ms a title frame in the middle with one in ten past 16 --
     * under what the mean asks for, and every one of those shown late. One
     * in ten of the last 60 timed past 0.96 of the period counts as over
     * too, once the 60 are all from after the last change. */
    if (D.ntail >= 60 && GV.frame - GV.last_change >= 60)
        for (i = 0; i < 60; i++) {
            if (D.tail[i] > 0.96 * budget)
                tail++;
            if (D.tail[i] > budget)
                missed++;
        }
    GV.over = stuck && (gpu > T + 0.06 * budget || tail >= 6) ? GV.over + 1 : 0;
    /* A busy outdoor view can miss repeatedly with a mean just under
     * budget. Use the same settled window as lighting before allowing
     * 80% / 75%, and keep single spikes from reducing resolution. */
    GV.over_period = stuck && (gpu > budget || missed >= 6) ? GV.over_period + 1 : 0;
    /* Room: at the whole size (or resolution not in it), a fifth of the
     * period under the aim -- what the dearest light costs, and more. */
    GV.room = GV.shed && (D.held_now || !vr_core_dynres() || D.level == 0) && gpu < T - 0.20 * budget
              ? GV.room + 1 : 0;
    if (GV.over >= GV_OVER && GV.frame - GV.last_change >= GV_SETTLE &&
        (next = vr_core_shed_next(GV.shed)) != 0 && GV.n < 4) {
        /* Out again soon after coming back: the next return waits longer. */
        if (GV.last_back && GV.frame - GV.last_back < GV_LASTED)
            GV.wait = GV.wait * 2 > GV_WAIT_MOST ? GV_WAIT_MOST : GV.wait * 2;
        GV.shed |= next;
        GV.order[GV.n++] = next;
        GV.outs++;
        GV.over = GV.over_period = 0;
        GV.last_change = GV.frame;
        vr_core_set_shed(GV.shed);
        LOGF("[VR] governor: %s off for now (GPU %.1f ms a title frame of %.1f, aiming for %.1f; "
             "%d of the last 60 past %.1f; dynamic resolution %s); back after %u frames with room\n",
             gv_name(next), gpu, budget, T, tail, 0.96 * budget,
             !vr_core_dynres() ? "off" : D.held_now ? "held whole" : "at its floor", GV.wait);
    } else if (GV.deep_on && D.read && GV.over_period >= GV_OVER && GV.frame - GV.last_change >= GV_SETTLE &&
               vr_core_shed_next(GV.shed) == 0 && vr_core_dynres() && !D.held_now &&
               D.level >= D.floor && D.floor < DR_N - 1) {
        /* Every light out and still over the period, resolution at its
         * floor: the floor a step down. */
        D.floor++;
        GV.deep++;
        GV.outs++;
        GV.over = GV.over_period = GV.deep_room = 0;
        GV.last_change = GV.frame;
        LOGF("[VR] governor: resolution let down to %.2f for now (GPU %.1f ms a title frame of %.1f "
             "with every light it can take out out, resolution at %.2f); its floor back after %u "
             "frames at or above %.2f\n", (double)k_dr_scale[D.floor], gpu, budget,
             (double)k_dr_scale[D.floor - 1], GV_WAIT, (double)k_dr_scale[D.base_floor]);
    } else if (GV.room >= GV.wait && GV.n > 0) {
        int back = GV.order[--GV.n];
        GV.shed &= ~back;
        GV.backs++;
        GV.room = 0;
        GV.last_change = GV.last_back = GV.frame;
        vr_core_set_shed(GV.shed);
        LOGF("[VR] governor: %s back (GPU %.1f ms a title frame of %.1f for %u frames)\n",
             gv_name(back), gpu, budget, GV.wait);
    }
    if (GV.last_back && GV.frame - GV.last_back >= GV_LASTED && GV.frame - GV.last_change >= GV_LASTED)
        GV.wait = GV_WAIT;
    /* The floor let down: back up a step after ten seconds with resolution
     * at or above where vr_dynres_min puts it. */
    if (GV.deep && D.read) {
        GV.deep_room = D.level <= D.base_floor ? GV.deep_room + 1 : 0;
        if (GV.deep_room >= GV_WAIT) {
            D.floor--;
            GV.deep--;
            GV.backs++;
            GV.deep_room = 0;
            GV.last_change = GV.frame;
            LOGF("[VR] governor: resolution's floor back up to %.2f (resolution at or above %.2f for "
                 "%u frames)\n", (double)k_dr_scale[D.floor], (double)k_dr_scale[D.base_floor], GV_WAIT);
        }
    }
}

static void governor_report(void)
{
    if (GV.shed || GV.deep || GV.outs || GV.backs)
        LOGF("[VR] governor: out now:%s%s%s%s%s%s; %u went, %u came back in this report\n",
             GV.shed & VR_SHED_SHADOWS ? " shadows" : "", GV.shed & VR_SHED_AO ? " ambient-occlusion" : "",
             GV.shed & VR_SHED_POOLS ? " pools" : "", GV.shed & VR_SHED_GLOWS ? " glows(half)" : "",
             GV.deep ? (GV.deep > 1 ? " resolution-floor(-2)" : " resolution-floor(-1)") : "",
             GV.shed || GV.deep ? "" : " nothing", GV.outs, GV.backs);
    GV.outs = GV.backs = 0;
}

static void rate_read(void)
{
    const char *v;

    if (G.read)
        return;
    G.read = 1;
    G.on = recomp_config_bool("RECOMP_VR_AUTO_RATE", "vr_auto_rate", 1);
    v = recomp_config_lookup("RECOMP_VR_AUTO_KEEP", "vr_auto_keep");
    G.keep = v && *v ? atoi(v) : 70;
    if (G.keep < 1 || G.keep > 100)
        G.keep = 70;
    G.full = 1;
    G.need = RATE_NEED;
}

/* Whether there is an even rate to fall back to: the title's held rate a
 * whole division of the display's (the display's rate is the menu's to
 * change, so asked every time). */
static int rate_divides(void)
{
    double q;

    rate_read();
    if (!G.on || X.title_rate <= 0 || X.refresh < 1.0f)
        return 0;
    q = (double)X.refresh / (double)X.title_rate;
    return q > 1.5 && q - (double)(int)(q + 0.5) < 0.02 && q - (double)(int)(q + 0.5) > -0.02;
}

/* The title falls back to its even rate by itself when the full one does
 * not hold: there is one, and it asks (FRAME RATE Auto). */
static int rate_falls_back(void)
{
    return rate_divides() && G.auto_on;
}

static void rate_ring_clear(void)
{
    G.rn = G.ri = G.r1 = 0;
}

int vr_rt_full_rate_holds(void)
{
    G.asked = 1;
    return !rate_divides() || G.full;
}

/* A title frame shown `d` headset frames after the one before. */
static void rate_shown(long long d)
{
    if (!G.full || !xbox_vr_world_paced() || !rate_divides())
        return;
    if (G.rn == RATE_RING)
        G.r1 -= G.ring[G.ri];
    else
        G.rn++;
    G.ring[G.ri] = d <= 1;
    G.r1 += G.ring[G.ri];
    G.ri = (G.ri + 1) % RATE_RING;
    if (G.rn >= RATE_RING * 3 / 4 && G.r1 * 100 < G.keep * G.rn) {
        if (G.returned && G.run < RATE_LASTED)
            G.need = G.need * 2 > RATE_NEED_MOST ? RATE_NEED_MOST : G.need * 2;
        else
            G.need = RATE_NEED;
        LOGF("[VR] frame rate: the full rate is not holding (%d of the last %d frames a headset "
             "frame apart, after %u frames of it): an even %d a second until %d frames in a row "
             "would fit (a frame's work now %.1f ms CPU, %.1f ms GPU)\n",
             G.r1, G.rn, G.run, X.title_rate, G.need, G.cpu_ms, G.gpu_ms);
        G.full = 0;
        G.returned = 0;
        G.good = 0;
        G.run = 0;
        G.to_even++;
        rate_ring_clear();
    }
}

/* A title frame done: its own time and the time handing it to the headset
 * (but for the waiting), seconds. */
static void rate_frame(double title_s, double present_s)
{
    double total = rhi_vulkan_gpu_ms_total(), gpu = total - G.gpu_total;
    double cpu = (title_s + present_s) * 1000.0;
    /* The display's own period: with SpaceWarp the runtime reports twice it. */
    double period = X.refresh > 1.0f ? 1000.0 / X.refresh : X.period > 0 ? (double)X.period * 1e-6 : 0.0;
    int asked = G.asked;

    rate_read();
    G.asked = 0;
    /* (While held on Auto the title still asks every frame, so this stays
     * set from the full rate to the even one and back.) */
    G.auto_on = asked;
    G.gpu_total = total;
    if (cpu > 0.0 && cpu < 100.0) {
        G.cpu_ms += (cpu - G.cpu_ms) * 0.1;
        G.gpu_ms += (gpu - G.gpu_ms) * 0.1;
        X.last_gpu_ms = (float)G.gpu_ms;
    }
    if (!asked || period <= 0.0 || !rate_divides()) {
        /* Not a frame the title could draw at the full rate (its menus, a
         * cutscene, a display that has no even rate under it): nothing is
         * counted, and what was counted starts again. */
        G.good = 0;
        rate_ring_clear();
        return;
    }
    G.run++;
    if (G.full) {
        G.n_full++;
        return;
    }
    G.n_even++;
    /* Room to spare: this frame's CPU work under 0.95 of the period and
     * the CPU's and GPU's, followed over ten frames or so, under 0.85 and
     * 0.9 (the GPU draws the scene while the next is prepared, so it needs
     * less room; a return that was too hopeful is taken back within a
     * second and costs the longer wait above). */
    if (cpu < 0.95 * period && G.cpu_ms < 0.85 * period && dynres_whole_ms(G.gpu_ms) < 0.90 * period)
        G.good++;
    else                /* a miss costs a second and a half of the count, not all of it:
                         * zeroed, one slow frame in half a minute kept a long wait from ever ending */
        G.good = G.good > RATE_NEED ? G.good - RATE_NEED : 0;
    if (G.good >= G.need) {
        LOGF("[VR] frame rate: %d frames in a row would fit the headset's %.1f ms (a frame's work "
             "%.1f ms CPU, %.1f ms GPU): the full rate again, after %u frames held\n",
             G.good, period, G.cpu_ms, G.gpu_ms, G.run);
        G.full = 1;
        G.returned = 1;
        G.good = 0;
        G.run = 0;
        G.to_full++;
        rate_ring_clear();
    }
}

static void report(void)
{
    double t = now_s();

    if (X.report_at == 0) {
        X.report_at = t + 5.0;
        return;
    }
    if (t < X.report_at)
        return;
    LOGF("[VR] %u title frames, %u headset frames at %.0f Hz, %u drawn in stereo "
         "(eyes and HUD %.2f ms average, %.2f worst); %s\n",
         X.title_frames, X.xr_frames, X.refresh, X.stereo_frames,
         X.stereo_frames ? X.eye_ms / X.stereo_frames : 0.0, X.eye_ms_max,
         X.focused ? "focused" : X.running ? "visible" : "not running");
    if (X.title_frames) {
        X.last_title_ms = (float)(X.t_title * 1000.0 / X.title_frames);
        X.last_wait_ms = (float)(X.t_wait * 1000.0 / X.title_frames);
    }
    if (X.title_frames && xbox_vr_single_pass()) {
        double n = (double)X.title_frames;
        LOGF("[VR] single pass, a title frame: title (both eyes) %.2f ms, onto the headset's "
             "images %.2f ms, waiting for the headset %.2f ms; shown %.2f ms after the time "
             "its eyes were located for (%.2f ms allowed for)\n",
             X.t_title * 1000.0 / n, X.t_copy * 1000.0 / n, X.t_wait * 1000.0 / n,
             X.late_n ? X.late_sum / X.late_n * 1e-6 : 0.0, X.late_ema * 1e-6);
        LOGF("[VR] the waits: first headset frame %.2f ms, the rest %.2f ms a title frame; "
             "%u headset frames not waited for (the title late), %u shown again (the title "
             "early, vr_even_frames)\n",
             X.t_wait_k[0] * 1000.0 / n, X.t_wait_k[1] * 1000.0 / n, X.late_skips, X.held_early);
        /* The cadence: all in one column is even; spread over two is the
         * judder of frames shown for one headset frame, then two. */
        LOGF("[VR] cadence: title frames shown 1 headset frame after the one before %u, 2 after "
             "%u, 3 after %u, 4 or more %u (under 1: %u); %u of %u paced by the title; worst "
             "title frame %.1f ms, worst wait %.1f ms\n",
             X.cad[1], X.cad[2], X.cad[3], X.cad[4], X.cad[0], X.paced_frames, X.title_frames,
             X.t_title_max * 1000.0, X.t_wait_max * 1000.0);
        if (X.sw_probe)
            LOGF("[VR] spacewarp %d: %u of %u title frames chained (%u with a scope's lens up), the "
                 "runtime's period %.2f ms on them, %u early slots after one, %u eye passes without "
                 "vectors, %u with the title's camera, %u cuts%s\n",
                 vr_core_spacewarp(), X.sw_chained, X.title_frames, X.sw_scoped,
                 X.sw_chained ? X.sw_period_sum / X.sw_chained * 1e-6 : 0.0, X.sw_early, X.sw_novec,
                 X.sw_with_cam, X.sw_cuts,
                 X.sw_dead ? " (off for this session)" : !X.has_sw ? " (not offered)" : "");
        /* A runtime that does not halve gives an early slot after nearly
         * every chained frame; a frame late for the GPU gives one now and
         * then (up to 30 of 264 in a heavy stretch). */
        if (X.sw_chained >= 60 && X.sw_early * 2 > X.sw_chained && !X.sw_dead) {
            X.sw_dead = 1;
            LOGF("[VR] spacewarp: the runtime does not halve the frame rate (%u early slots after "
                 "%u chained frames): off for this session\n", X.sw_early, X.sw_chained);
        }
        X.sw_chained = X.sw_early = X.sw_novec = X.sw_with_cam = X.sw_cuts = X.sw_scoped = 0;
        X.sw_period_sum = 0;
        if (X.direct_frames || X.copied_frames) {
            char graded[128];
            graded[0] = 0;
            if (X.graded_frames)
                snprintf(graded, sizeof graded, " (colour settings blended onto %u of them)",
                         X.graded_frames);
            if (X.lens_frames) {
                size_t at = strlen(graded);
                snprintf(graded + at, sizeof graded - at, " (%u with the scope's lens in them)",
                         X.lens_frames);
            }
            LOGF("[VR] drawn straight to the headset: %u of %u stereo title frames%s%s%s\n",
                 X.direct_frames, X.direct_frames + X.copied_frames, graded,
                 X.copied_frames && X.direct_why ? "; the rest copied onto its images: " : "",
                 X.copied_frames && X.direct_why ? X.direct_why : "");
        }
        if (X.direct_ab) {
            /* The GPU's whole time a title frame in this window, counted
             * only when every title frame in it was a stereo one of the
             * window's kind (direct: no menu, no virtual screen, no scope;
             * foveation: every one in stereo). */
            static const char *const names[8][2] = {
                { "", "" }, { "drawn straight", "copied" }, { "foveated", "whole" },
                { "lights late", "lights where asked" }, { "lights at the present", "lights where asked" },
                { "scene whole", "scene at the floor" }, { "lights at half resolution", "lights whole" },
                { "laser in the eyes' pass", "laser after it" } };
            double total = rhi_vulkan_gpu_ms_total(), ms = total - X.ab_gpu_at;
            int kind = X.direct_ab_off ? 1 : 0, m = X.direct_ab >= 2 ? X.direct_ab : 1;
            unsigned mine = m == 5 ? X.direct_frames : m >= 2 ? X.stereo_frames
                          : kind ? X.copied_frames : X.direct_frames;
            /* Two frames of slack: the first frame shown after a report was
             * drawn before it, the other way, and the GPU's time comes in a
             * frame or two late. A window with a frame drawn smaller by
             * dynamic resolution compares nothing but that (but for "scale"). */
            int whole = X.ab_gpu_at > 0.0 && X.title_frames >= 100 && mine + 2 >= X.title_frames &&
                        (m == 5 || !D.window_scaled);
            X.ab_gpu_at = total;
            if (whole) {
                X.ab_ms[kind] += ms;
                X.ab_n[kind] += X.title_frames;
            }
            LOGF("[VR] vr_ab: this window %s, GPU %.2f ms a title frame%s; so far %s %.2f ms "
                 "(%u frames), %s %.2f ms (%u frames)\n",
                 names[m][kind], X.title_frames ? ms / X.title_frames : 0.0,
                 whole ? "" : m != 5 && D.window_scaled ? " (not counted: dynamic resolution moved)"
                                    : " (not counted: not all its frames were of that kind)",
                 names[m][0], X.ab_n[0] ? X.ab_ms[0] / X.ab_n[0] : 0.0, X.ab_n[0],
                 names[m][1], X.ab_n[1] ? X.ab_ms[1] / X.ab_n[1] : 0.0, X.ab_n[1]);
            X.direct_ab_off ^= 1;
            if (m == 2)
                rhi_vulkan_set_foveation_msaa(!X.direct_ab_off);
            if (m == 3 || m == 4)
                xbox_D3D8SetLightsLate(X.direct_ab_off ? 0 : m == 4 ? 2 : 1);
            if (m == 6)
                xbox_D3D8SetLightsHalf(X.direct_ab_off ? 0 : 1);
        }
        X.direct_frames = X.copied_frames = X.graded_frames = X.lens_frames = 0;
        if (X.laser_frames_scene || X.laser_frames_after)
            LOGF("[VR] the laser sight: %u title frames drawn in the eyes' own pass, %u after it "
                 "(onto the headset's images)\n", X.laser_frames_scene, X.laser_frames_after);
        X.laser_frames_scene = X.laser_frames_after = 0;
        if (X.hud_frames)
            LOGF("[VR] the HUD on its own layer: %u title frames\n", X.hud_frames);
        X.hud_frames = 0;
        dynres_report();
        governor_report();
        if (G.n_full || G.n_even || G.to_even || G.to_full)
            LOGF("[VR] frame rate (the title asked): %u frames at the full rate, %u held to an "
                 "even %d; to even %u times, back to full %u; a frame's work %.1f ms CPU, "
                 "%.1f ms GPU; %d frames in a row to return, %d so far\n",
                 G.n_full, G.n_even, X.title_rate, G.to_even, G.to_full, G.cpu_ms, G.gpu_ms,
                 G.need, G.good);
        G.n_full = G.n_even = G.to_even = G.to_full = 0;
    } else if (X.title_frames) {
        double n = (double)X.title_frames, k = X.stereo_frames ? (double)X.stereo_frames : 1.0;
        LOGF("[VR] a title frame: title %.2f ms, waiting for the headset %.2f ms; "
             "a stereo frame: left eye %.2f, right eye %.2f, HUD %.2f, copies %.2f ms\n",
             X.t_title * 1000.0 / n, X.t_wait * 1000.0 / n,
             X.t_replay[0] * 1000.0 / k, X.t_replay[1] * 1000.0 / k,
             X.t_replay[2] * 1000.0 / k, X.t_copy * 1000.0 / k);
    }
    X.late_sum = 0;
    X.late_n = 0;
    X.title_frames = X.xr_frames = X.stereo_frames = 0;
    X.eye_ms = X.eye_ms_max = 0;
    X.t_title = X.t_replay[0] = X.t_replay[1] = X.t_replay[2] = X.t_copy = X.t_wait = 0;
    X.t_wait_k[0] = X.t_wait_k[1] = 0;
    X.late_skips = 0;
    X.held_early = 0;
    memset(X.cad, 0, sizeof X.cad);
    X.paced_frames = 0;
    X.t_title_max = X.t_wait_max = 0;
    X.report_at = t + 5.0;
}

static void draw_screen(void)
{
    uint32_t idx;
    RhiView *dst = chain_acquire(&X.chain[SC_SCREEN], &idx);

    if (!dst)
        return;
    resolve_scene(dst, X.chain[SC_SCREEN].w, X.chain[SC_SCREEN].h);
    chain_release(&X.chain[SC_SCREEN], idx);
}

static void draw_wheel(const VrWheelView *wv)
{
    uint32_t idx;
    RhiView *dst = chain_acquire(&X.chain[SC_WHEEL], &idx);

    if (!dst)
        return;
    vr_draw_wheel(dst, X.chain[SC_WHEEL].w, wv);
    chain_release(&X.chain[SC_WHEEL], idx);
}

/* ── composition ──────────────────────────────────────────────────────── */

static XrSwapchainSubImage sub(const Chain *c)
{
    XrSwapchainSubImage s;
    memset(&s, 0, sizeof s);
    s.swapchain = c->sc;
    s.imageRect.extent.width = (int32_t)c->w;
    s.imageRect.extent.height = (int32_t)c->h;
    return s;
}

static XrSwapchainSubImage sub_layer(const Chain *c, uint32_t layer)
{
    XrSwapchainSubImage s = sub(c);
    s.imageArrayIndex = layer;
    return s;
}

/* ... its top-left w x h only (dynamic resolution), over the same field
 * of view; 0 for the whole. */
static XrSwapchainSubImage sub_layer_part(const Chain *c, uint32_t layer, uint32_t w, uint32_t h)
{
    XrSwapchainSubImage s = sub_layer(c, layer);
    if (w && h && w <= c->w && h <= c->h) {
        s.imageRect.extent.width = (int32_t)w;
        s.imageRect.extent.height = (int32_t)h;
    }
    return s;
}

/* A quad turned to face `eye` from `at`, kept upright. */
static VrQ facing(VrV3 at, VrV3 eye)
{
    VrV3 z = v3_norm(v3_sub(eye, at)), up = v3(0, 1, 0), x, y;
    double m00, m11, m22, t;
    VrQ q;

    x = v3_norm(v3_cross(up, z));
    if (v3_len(x) < 1e-6)
        x = v3(1, 0, 0);
    y = v3_cross(z, x);
    m00 = x.x; m11 = y.y; m22 = z.z;
    t = m00 + m11 + m22;
    if (t > 0) {
        double s = sqrt(t + 1.0) * 2;
        q.w = 0.25 * s; q.x = (y.z - z.y) / s; q.y = (z.x - x.z) / s; q.z = (x.y - y.x) / s;
    } else if (m00 > m11 && m00 > m22) {
        double s = sqrt(1.0 + m00 - m11 - m22) * 2;
        q.w = (y.z - z.y) / s; q.x = 0.25 * s; q.y = (y.x + x.y) / s; q.z = (z.x + x.z) / s;
    } else if (m11 > m22) {
        double s = sqrt(1.0 + m11 - m00 - m22) * 2;
        q.w = (z.x - x.z) / s; q.x = (y.x + x.y) / s; q.y = 0.25 * s; q.z = (z.y + y.z) / s;
    } else {
        double s = sqrt(1.0 + m22 - m00 - m11) * 2;
        q.w = (x.y - y.x) / s; q.x = (z.x + x.z) / s; q.y = (z.y + y.z) / s; q.z = 0.25 * s;
    }
    return q_norm(q);
}

/* The VR menu's panel as its MENU PANEL rows set it; curved only where the
 * runtime draws a cylinder. */
static void menu_panel(float *w, float *h, float *dist, int *curved)
{
    vr_core_menu_panel(w, h, dist, curved);
    if (!X.has_cyl)
        *curved = 0;
}

/* stereo: 0 the virtual screen, 1 the eyes with the HUD's own panel (the
 * replay), 2 the eyes alone (single pass: the HUD is in their pictures). */
static void end_frame(XrTime t, int stereo, int wheel_open)
{
    XrCompositionLayerProjectionView pv[2];
    XrCompositionLayerProjection proj = { XR_TYPE_COMPOSITION_LAYER_PROJECTION };
    XrCompositionLayerSettingsFB ls = { XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB };
    XrCompositionLayerQuad hud = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    XrCompositionLayerQuad screen = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    XrCompositionLayerQuad button = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    XrCompositionLayerQuad wheel = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    XrCompositionLayerQuad menu = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    XrCompositionLayerCylinderKHR menu_cyl = { XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR };
    XrCompositionLayerQuad lens = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    XrCompositionLayerQuad hq[VR_HUD_PIECES];
    const XrCompositionLayerBaseHeader *layers[7 + VR_HUD_PIECES];
    XrFrameEndInfo fe = { XR_TYPE_FRAME_END_INFO };
    uint32_t n = 0;
    int e;
    /* A paused frame shows the eyes' images again: with the eyes they were
     * drawn for, not the ones since located for the next title frame. */
    const XrView *views = X.menu_frame || X.again ? X.shown_views : X.views;

    /* The eyes' poses as the runtime located them; never a zero rotation. */
    for (e = 0; e < 2 && stereo; e++) {
        const XrQuaternionf *o = &views[e].pose.orientation;
        if (o->x * o->x + o->y * o->y + o->z * o->z + o->w * o->w < 0.5f)
            stereo = 0;
    }
    XrCompositionLayerSpaceWarpInfoFB swi[2];
    int sw = X.sw_ready && !X.again && !X.menu_frame;

    X.sw_last = 0;
    if (stereo && (X.eyes_direct ? X.direct.c.drawn : X.chain[SC_EYE0].drawn && X.chain[SC_EYE1].drawn)) {
        for (e = 0; e < 2; e++) {
            memset(&pv[e], 0, sizeof pv[e]);
            pv[e].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
            pv[e].pose = views[e].pose;
            pv[e].fov = views[e].fov;
            /* (a copied frame's part is the same part of each eye's own
             * image: shown_w is 0 when the copy filled the image) */
            pv[e].subImage = X.eyes_direct ? sub_layer_part(&X.direct.c, (uint32_t)e, X.shown_w, X.shown_h)
                                           : sub_layer_part(&X.chain[SC_EYE0 + e], 0, X.shown_w, X.shown_h);
            if (sw) {
                /* Motion vectors and depth for the runtime's in-between
                 * frame: no motion of the app's space (identity), depth 0..1
                 * forward from 5 cm to infinity. */
                memset(&swi[e], 0, sizeof swi[e]);
                swi[e].type = XR_TYPE_COMPOSITION_LAYER_SPACE_WARP_INFO_FB;
                swi[e].motionVectorSubImage = sub(&X.sw_mv[e]);
                swi[e].depthSubImage = sub(&X.sw_depth[e]);
                swi[e].appSpaceDeltaPose.orientation.w = 1.0f;
                swi[e].minDepth = 0.0f;
                swi[e].maxDepth = 1.0f;
                swi[e].nearZ = 0.05f;
                swi[e].farZ = INFINITY;
                pv[e].next = &swi[e];
            }
        }
        X.sw_last = sw;
        proj.space = X.play;
        proj.viewCount = 2;
        proj.views = pv;
        if (X.layer_flags) {
            ls.layerFlags = X.layer_flags;
            proj.next = &ls;
        }
        layers[n++] = (const XrCompositionLayerBaseHeader *)&proj;
        if (stereo == 1 && X.chain[SC_HUD].drawn) {
            float d = vr_core_hud_distance(), hh = 2.0f * d * tanf(vr_core_hud_height_deg() * 0.5f * (float)M_PI / 180.0f);
            hud.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            hud.space = X.view;
            hud.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            hud.subImage = sub(&X.chain[SC_HUD]);
            hud.pose.orientation.w = 1.0f;
            hud.pose.position.z = -d;
            hud.size.width = hh * 4.0f / 3.0f;
            hud.size.height = hh;
            layers[n++] = (const XrCompositionLayerBaseHeader *)&hud;
        }
        if (stereo == 2 && X.hud_shown && X.chain[SC_LAYER].drawn) {
            /* The HUD's own layer: a quad for each piece the frame drew, its
             * part of the image -- ahead fixed to the head, the gun's and
             * the wrist's where the frame put their planes in the room. */
            int pc;
            for (pc = 0; pc < VR_HUD_PIECES; pc++) {
                XrCompositionLayerQuad *q = &hq[pc];
                const VrHudPiece *hp = &X.hud_piece[pc];
                if (!(X.hud_shown & (1u << pc)) || hp->w <= 0.0 || hp->h <= 0.0)
                    continue;
                memset(q, 0, sizeof *q);
                q->type = XR_TYPE_COMPOSITION_LAYER_QUAD;
                q->layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                q->space = hp->in_view ? X.view : X.play;
                q->eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                q->subImage = sub(&X.chain[SC_LAYER]);
                q->subImage.imageRect.offset.x = hp->part[0];
                q->subImage.imageRect.offset.y = hp->part[1];
                q->subImage.imageRect.extent.width = hp->part[2];
                q->subImage.imageRect.extent.height = hp->part[3];
                q->pose = to_xr(hp->pose);
                q->size.width = (float)hp->w;
                q->size.height = (float)hp->h;
                layers[n++] = (const XrCompositionLayerBaseHeader *)q;
            }
        }
    } else if (X.chain[SC_SCREEN].drawn) {
        VrPose body = vr_core_screen_pose(), at;
        float d = vr_core_screen_distance(), w = 2.0f * d * tanf(vr_core_screen_width_deg() * 0.5f * (float)M_PI / 180.0f);
        /* Before the head has first been located there is no body yet: an
         * all-zero rotation, which the runtime refuses (XR_ERROR_POSE_INVALID)
         * and takes the whole frame with it. Straight ahead until then. */
        if (body.q.x * body.q.x + body.q.y * body.q.y + body.q.z * body.q.z +
            body.q.w * body.q.w < 0.5)
            body = pose_ident();
        at.q = body.q;
        at.p = pose_apply(body, v3(0, 0, -d));
        screen.space = X.play;
        screen.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        screen.subImage = sub(&X.chain[SC_SCREEN]);
        screen.pose = to_xr(at);
        screen.size.width = w;
        screen.size.height = w * 0.75f;
        layers[n++] = (const XrCompositionLayerBaseHeader *)&screen;
        {
            /* The VR menu's button to the screen's right, facing the
             * player (vr_core_screen_button). */
            VrScreenButton sb;
            if (X.chain[SC_BUTTON].drawn && vr_core_screen_button(&sb)) {
                button.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                button.space = X.play;
                button.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                button.subImage = sub(&X.chain[SC_BUTTON]);
                button.pose = to_xr(sb.pose);
                button.size.width = sb.w;
                button.size.height = sb.h;
                layers[n++] = (const XrCompositionLayerBaseHeader *)&button;
            }
        }
    }
    if (wheel_open && X.chain[SC_WHEEL].drawn && X.vv.valid) {
        VrWheelView wv;
        VrPose at;
        VrV3 mid, eye;
        float rsz;
        int h;
        vr_core_wheel_view(&wv);
        h = wv.hand;
        if (wv.ring && vr_core_ring_pose(&mid, &eye, &rsz)) {
            /* The hand wheel: where it opened round the gun hand, facing
             * the head as it was then -- fixed in the room, so the hand
             * moves over it (vr_core.c ring_point picks in this plane). */
            at.p = mid;
            at.q = facing(mid, eye);
            wheel.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            wheel.space = X.play;
            wheel.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            wheel.subImage = sub(&X.chain[SC_WHEEL]);
            wheel.pose = to_xr(at);
            wheel.size.width = rsz;
            wheel.size.height = rsz;
            layers[n++] = (const XrCompositionLayerBaseHeader *)&wheel;
        } else if (X.vv.hand_valid[h]) {
            VrV3 hand = X.vv.grip[h].p, away = v3_sub(hand, X.vv.head.p);
            away.y = 0;
            away = v3_norm(away);
            float sz = 0.30f;
            at.p = v3_add(v3_add(hand, v3(0, 0.22, 0)), v3_scale(away, 0.06));
            at.q = facing(at.p, X.vv.head.p);
            wheel.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            wheel.space = X.play;
            wheel.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            wheel.subImage = sub(&X.chain[SC_WHEEL]);
            wheel.pose = to_xr(at);
            wheel.size.width = sz;
            wheel.size.height = sz;
            layers[n++] = (const XrCompositionLayerBaseHeader *)&wheel;
        }
    }
    if (stereo && X.lens_on && !X.menu_frame && X.chain[SC_LENS].drawn) {
        /* The scope's lens on the gun's eyepiece, square to the gun's aim
         * and facing back along it, as an eyepiece is: it turns with the
         * gun, not with the head (vr_core.c scope_update). */
        VrPose at = X.lens.lens;
        lens.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        lens.space = X.play;
        lens.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        lens.subImage = sub(&X.chain[SC_LENS]);
        lens.pose = to_xr(at);
        lens.size.width = X.lens.size;
        lens.size.height = X.lens.size;
        layers[n++] = (const XrCompositionLayerBaseHeader *)&lens;
    }
    if ((X.menu_frame || X.menu_live) && X.chain[SC_MENU].drawn) {
        /* The VR menu's panel: flat, a quad `dist` ahead of where the head
         * was as it opened; or curved, a piece of a cylinder round that
         * place, as wide round as the quad is across. */
        float w, h, dist;
        int curved;
        menu_panel(&w, &h, &dist, &curved);
        if (curved) {
            menu_cyl.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            menu_cyl.space = X.play;
            menu_cyl.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            menu_cyl.subImage = sub(&X.chain[SC_MENU]);
            menu_cyl.pose = to_xr(X.menu_at);
            menu_cyl.radius = dist;
            menu_cyl.centralAngle = w / dist;
            menu_cyl.aspectRatio = w / h;
            layers[n++] = (const XrCompositionLayerBaseHeader *)&menu_cyl;
        } else {
            VrPose at;
            at.q = X.menu_at.q;
            at.p = pose_apply(X.menu_at, v3(0, 0, -dist));
            menu.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            menu.space = X.play;
            menu.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            menu.subImage = sub(&X.chain[SC_MENU]);
            menu.pose = to_xr(at);
            menu.size.width = w;
            menu.size.height = h;
            layers[n++] = (const XrCompositionLayerBaseHeader *)&menu;
        }
    }
    fe.displayTime = t;
    fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    fe.layerCount = n;
    fe.layers = layers;
    if (!xr_ok(p_xrEndFrame(X.session, &fe), "xrEndFrame") && X.sw_last && !X.sw_dead) {
        X.sw_dead = 1;
        LOGF("[VR] spacewarp: a frame with it was refused: off for this session\n");
    }
    X.sw_ready = 0;
}

/* ── the single pass's frame ──────────────────────────────────────────
 *
 * The title's own frame has drawn both eyes into the two layers of its
 * scene (src/d3d/d3d8_vr_eyes.h), through the eyes located for it at the
 * end of the title frame before (locate_all, at next_display_time). Here,
 * once per title frame: the layers go onto the eyes' images (or the left
 * one onto the virtual screen), and the projection layer is given the poses
 * the frame was drawn with; a second headset frame at 90 Hz shows the same
 * images again, which the compositor re-projects. Then the eyes for the
 * next title frame are located, so that what the title reads of the head,
 * its camera, the eyes' matrices and the layer's poses are one moment. */

enum { MAX_OUT = 4 };

/* Every image a headset frame shows: acquired first, drawn, made ready, then
 * one submission and the releases. A submission per image made each next
 * image wait for the GPU to finish the one before. */
/* The scope's lens's four corners in eye e's clip space (as the eye was
 * drawn: X.views, its pose and field of view), x right and y up, z near
 * the front; 0 if a corner is at or behind the eye. */
static int lens_clip(int e, const VrScopeView *sv, float out[16])
{
    static const int sx[4] = { -1, 1, -1, 1 }, sy[4] = { 1, 1, -1, -1 };
    VrPose inv = pose_inv(from_xr(X.views[e].pose));
    double tl = tan(X.views[e].fov.angleLeft), tr = tan(X.views[e].fov.angleRight);
    double tu = tan(X.views[e].fov.angleUp), td = tan(X.views[e].fov.angleDown);
    VrV3 r = q_rotate(sv->lens.q, v3(1, 0, 0)), u = q_rotate(sv->lens.q, v3(0, 1, 0));
    double h = sv->size * 0.5;
    int k;

    if (tr - tl < 1e-4 || tu - td < 1e-4 || h <= 0.0)
        return 0;
    for (k = 0; k < 4; k++) {
        VrV3 p = v3_add(sv->lens.p, v3_add(v3_scale(r, sx[k] * h), v3_scale(u, sy[k] * h)));
        VrV3 q = pose_apply(inv, p);
        double w = -q.z;
        if (w < 0.005)
            return 0;
        out[k * 4 + 0] = (float)((2.0 * q.x - (tr + tl) * w) / (tr - tl));
        out[k * 4 + 1] = (float)((2.0 * q.y - (tu + td) * w) / (tu - td));
        out[k * 4 + 2] = (float)(0.001 * w);
        out[k * 4 + 3] = (float)w;
    }
    return 1;
}

/* A dot sight's dot for eye e: the sight's glass is the lens's disc (its
 * place, its size, square to the gun's aim), and the dot is as far away as
 * anything along that aim -- 30 m from the eye, facing it, 0.8 degrees
 * across with its glow -- so it sits where the shots go far off. An eye
 * sees it only through the glass: its line along the aim must pass within
 * the disc, fading over the outer quarter. 0 when it does not. */
static int sight_dot_clip(int e, const VrScopeView *sv, float out[16], float *seen)
{
    static const int sx[4] = { -1, 1, -1, 1 }, sy[4] = { 1, 1, -1, -1 };
    VrPose eye = from_xr(X.views[e].pose), inv = pose_inv(eye);
    double tl = tan(X.views[e].fov.angleLeft), tr = tan(X.views[e].fov.angleRight);
    double tu = tan(X.views[e].fov.angleUp), td = tan(X.views[e].fov.angleDown);
    VrV3 d = q_rotate(sv->lens.q, v3(0, 0, -1)), r = q_rotate(eye.q, v3(1, 0, 0));
    VrV3 u = q_rotate(eye.q, v3(0, 1, 0)), far, at;
    double rad = sv->size * 0.5, t, off, h;
    int k;

    if (tr - tl < 1e-4 || tu - td < 1e-4)
        return 0;
    *seen = 1.0f;
    if (!sv->mounted) {
        t = v3_dot(v3_sub(sv->lens.p, eye.p), d);
        if (t <= 0.0 || rad <= 0.0)
            return 0;
        at = v3_add(eye.p, v3_scale(d, t));
        off = v3_len(v3_sub(at, sv->lens.p));
        if (off >= rad)
            return 0;
        *seen = off <= 0.75 * rad ? 1.0f : (float)((rad - off) / (0.25 * rad));
    }
    far = v3_add(eye.p, v3_scale(d, 30.0));
    h = 30.0 * tan(0.4 * M_PI / 180.0);
    for (k = 0; k < 4; k++) {
        VrV3 p = v3_add(far, v3_add(v3_scale(r, sx[k] * h), v3_scale(u, sy[k] * h)));
        VrV3 q = pose_apply(inv, p);
        double w = -q.z;
        if (w < 0.005)
            return 0;
        out[k * 4 + 0] = (float)((2.0 * q.x - (tr + tl) * w) / (tr - tl));
        out[k * 4 + 1] = (float)((2.0 * q.y - (tu + td) * w) / (tu - td));
        out[k * 4 + 2] = (float)(0.001 * w);
        out[k * 4 + 3] = (float)w;
    }
    return 1;
}

/* A beam from a to b (the room's space, metres), `half` wide each side,
 * facing eye e: its four corners through that eye's projection (corner k
 * at uv (k & 1, k >> 1): x across, y along from a). 0 when it reaches
 * behind the eye. */
static int beam_clip(int e, VrV3 a, VrV3 b, double half, float out[16])
{
    VrPose eye = from_xr(X.views[e].pose), inv = pose_inv(eye);
    double tl = tan(X.views[e].fov.angleLeft), tr = tan(X.views[e].fov.angleRight);
    double tu = tan(X.views[e].fov.angleUp), td = tan(X.views[e].fov.angleDown);
    VrV3 along = v3_sub(b, a), side, pts[4];
    int k;

    if (tr - tl < 1e-4 || tu - td < 1e-4)
        return 0;
    side = v3_cross(along, v3_sub(eye.p, a));
    if (v3_len(side) < 1e-9)
        return 0;
    side = v3_scale(v3_norm(side), half);
    pts[0] = v3_sub(a, side); pts[1] = v3_add(a, side);
    pts[2] = v3_sub(b, side); pts[3] = v3_add(b, side);
    for (k = 0; k < 4; k++) {
        VrV3 q = pose_apply(inv, pts[k]);
        double w = -q.z;
        if (w < 0.01)
            return 0;
        out[k * 4 + 0] = (float)((2.0 * q.x - (tr + tl) * w) / (tr - tl));
        out[k * 4 + 1] = (float)((2.0 * q.y - (tu + td) * w) / (tu - td));
        out[k * 4 + 2] = (float)(0.001 * w);
        out[k * 4 + 3] = (float)w;
    }
    return 1;
}

static int sw_frame_wanted(int stereo);
static int sw_make(void);

/* A pose as the rows of a 3x4 matrix (rotation, then the translation). */
static void m34_from_pose(VrPose p, double m[12])
{
    double x = p.q.x, y = p.q.y, z = p.q.z, w = p.q.w;

    m[0] = 1 - 2 * (y * y + z * z); m[1] = 2 * (x * y - z * w);     m[2] = 2 * (x * z + y * w);     m[3] = p.p.x;
    m[4] = 2 * (x * y + z * w);     m[5] = 1 - 2 * (x * x + z * z); m[6] = 2 * (y * z - x * w);     m[7] = p.p.y;
    m[8] = 2 * (x * z - y * w);     m[9] = 2 * (y * z + x * w);     m[10] = 1 - 2 * (x * x + y * y); m[11] = p.p.z;
}

static void m34_mul(const double a[12], const double b[12], double out[12])
{
    double r[12];
    int i, j;

    for (i = 0; i < 3; i++) {
        for (j = 0; j < 4; j++)
            r[i * 4 + j] = a[i * 4 + 0] * b[0 * 4 + j] + a[i * 4 + 1] * b[1 * 4 + j] + a[i * 4 + 2] * b[2 * 4 + j];
        r[i * 4 + 3] += a[i * 4 + 3];
    }
    memcpy(out, r, sizeof r);
}

/* The title's camera's motion between two frames, in the camera space the
 * eyes are drawn about (tracking axes, metres: x right, y up, z back): a
 * point there now -> where it was there before. The title's camera space is
 * x right, y up, z forward in its units (xbox_vr_hand_aim), so its moves are
 * mirrored in z and divided by the units a metre. 0 when either frame has no
 * title camera; -1 for a cut (a jump of over a metre or 30 degrees), which
 * gets no motion. */
static int sw_title_motion(const VrSwCam *was, const VrSwCam *now, double g[12])
{
    static const double s[3] = { 1.0, 1.0, -1.0 };
    double d[9], t[3], dp[3], tr, len;
    int i, j, k;

    if (!was->have_title || !now->have_title)
        return 0;
    for (k = 0; k < 3; k++)
        dp[k] = now->tpos[k] - was->tpos[k];
    for (i = 0; i < 3; i++) {
        t[i] = 0.0;
        for (k = 0; k < 3; k++)
            t[i] += was->trot[k * 3 + i] * dp[k];
        for (j = 0; j < 3; j++) {
            d[i * 3 + j] = 0.0;
            for (k = 0; k < 3; k++)
                d[i * 3 + j] += was->trot[k * 3 + i] * now->trot[k * 3 + j];
        }
    }
    tr = d[0] + d[4] + d[8];
    len = sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]) / now->upm;
    if (len > 1.0 || tr < 1.0 + 2.0 * cos(30.0 * M_PI / 180.0))
        return -1;
    for (i = 0; i < 3; i++) {
        for (j = 0; j < 3; j++)
            g[i * 4 + j] = s[i] * s[j] * d[i * 3 + j];
        g[i * 4 + 3] = s[i] * t[i] / now->upm;
    }
    return 1;
}

/* Modes 2 and 3: eye e's vectors from the scene's depth -- each pixel back to
 * a point in front of the eye, then to where it was seen from the eye of the
 * frame before (its eyes, kept in X.shown_views until this frame is shown):
 * the head's motion and, with the title's camera given
 * (xbox_vr_set_title_camera), the camera's own -- walking, the stick's turn.
 * It was the head's alone at first, and motion and head tracking were
 * juddery and unstable: every step and stick turn moved the world with no
 * motion handed over. With no frame before within 2.5 of the runtime's
 * periods, or a cut, none. */
static void sw_vectors(int e, RhiView *mv, RhiView *dv, const VrSwCam *cam_now)
{
    VrSpaceWarpEye s;
    UINT dw = 0, dh = 0;
    const XrView *now = &X.views[e], *was = &X.shown_views[e];
    const XrQuaternionf *o = &was->pose.orientation;
    int have_was = o->x * o->x + o->y * o->y + o->z * o->z + o->w * o->w > 0.5f &&
                   X.sw_prev_time > 0 && X.period > 0 &&
                   X.last_display - X.sw_prev_time <= (XrTime)(2.5 * (double)X.period);
    double a[12], b[12], g[12], rel[12];
    int k, moved = 0;

    if (have_was && X.sw_cam_prev_ok) {
        moved = sw_title_motion(&X.sw_cam_prev, cam_now, g);
        if (moved < 0) {
            have_was = 0;               /* a cut: no motion */
            X.sw_cuts++;
        }
    }
    memset(&s, 0, sizeof s);
    s.bd.depth = xbox_D3D8VrSceneDepthView(&dw, &dh);
    if (!s.bd.depth || !dw || !dh || !vr_core_beam_depth(&s.bd)) {
        X.sw_novec++;
        return;
    }
    /* No gun slice known yet (none drawn this session, or vr_laser_depth
     * 1): the HUD's plane (2D z 0.001) and any gun pixel still lie under
     * the world's depth just past its near plane: below that, nothing moves
     * with the world. */
    if (s.bd.gun_below < 0.0f && s.bd.world_ab[0] > 0.0f && s.bd.world_ab[1] < 0.0f) {
        double wnear = -(double)s.bd.world_ab[1] / s.bd.world_ab[0];
        s.bd.gun_below = (float)(s.bd.world_ab[0] + s.bd.world_ab[1] / (wnear * 1.02));
    }
    s.bd.layer = e;
    {
        /* The part of the scene that was drawn into, not the whole image:
         * with dynamic resolution the frame is the top-left part of its
         * image, and the vectors' pixels are spread over that part alone
         * (the pass reads the depth at its own pixel times this scale, and
         * works the eye's ray out from its own picture's place, which the
         * scale does not touch). Read here, before dynres_frame chooses the
         * next frame's size. At first the vectors' modes held the frame
         * whole instead. */
        UINT aw = 0, ah = 0;
        xbox_D3D8SceneActive(&aw, &ah);
        if (aw && aw < dw)
            dw = aw;
        if (ah && ah < dh)
            dh = ah;
    }
    s.bd.scale_x = (float)dw / (float)X.sw_w;
    s.bd.scale_y = (float)dh / (float)X.sw_h;
    if (!have_was)
        was = now;
    s.tan_cur[0] = tanf(now->fov.angleLeft);
    s.tan_cur[1] = tanf(now->fov.angleRight);
    s.tan_cur[2] = tanf(now->fov.angleUp);
    s.tan_cur[3] = tanf(now->fov.angleDown);
    s.tan_prev[0] = tanf(was->fov.angleLeft);
    s.tan_prev[1] = tanf(was->fov.angleRight);
    s.tan_prev[2] = tanf(was->fov.angleUp);
    s.tan_prev[3] = tanf(was->fov.angleDown);
    /* The current eye's view space to the previous eye's: into the camera
     * the frame was drawn about, through the title camera's motion, out of
     * the camera before into its eye. Without the title's camera, the two
     * cameras taken as one: inv(was) * now, the head's motion alone. */
    if (moved > 0) {
        m34_from_pose(pose_mul(pose_inv(from_xr(was->pose)), X.sw_cam_prev.cam), a);
        m34_from_pose(pose_mul(pose_inv(cam_now->cam), from_xr(now->pose)), b);
        m34_mul(g, b, rel);
        m34_mul(a, rel, rel);
        X.sw_with_cam++;
    } else {
        m34_from_pose(pose_mul(pose_inv(from_xr(was->pose)), from_xr(now->pose)), rel);
    }
    for (k = 0; k < 12; k++)
        s.r[k] = (float)rel[k];
    s.flip_y = X.sw_flip_y || vr_core_spacewarp() == 3;
    vr_draw_spacewarp(mv, dv, X.sw_w, X.sw_h, &s);
}

/* The laser sight's beams into the scene's own pass, at the title's present
 * (xbox_vr_scene_laser, vr_laser_in_scene): both eyes in one draw each, as
 * the frame's own draws are, hidden by the depth test against the scene's
 * depth while it is still the pass's. Drawn onto each eye's image after the
 * pass had ended (present_title_frame), the beams read both eyes' pictures
 * back in and wrote them out again (about 16 MB each way a title frame at
 * dynamic resolution's floor), and the scene's depth had to be written out
 * for their test: the "copies" submission cost 2.2 ms of the GPU a title
 * frame though nothing was copied. The test differs from kBeamEye's in one
 * way: a pixel of the gun's own slice of depth hides the beam wherever they
 * cross, as it is in front of every world depth, where kBeamEye's let the
 * beam show over the gun within vr_laser_gun_bias (5 mm, at the muzzle) and
 * over a gun drawn farther away than the beam (a pair's other gun). The
 * HUD's pieces lie in that slice too, so this is done only while the HUD is
 * on its own layer, out of the eyes; else, and when the scene cannot take
 * it (vr_scene_laser), the beams are drawn afterwards as before. */
void vr_rt_scene_laser(struct RhiView *rtv, struct RhiView *dsv, unsigned w, unsigned h)
{
    static const float red[4] = { 1.0f, 0.08f, 0.05f, 0.85f };
    static int said;
    VrBeamDepth bd;
    VrV3 la, lb;
    float corner[32];
    int beam, e, k, drawn = 0;

    X.laser_in_scene = 0;
    if (!rtv || !dsv || !w || !h || !X.laser_scene || !X.hud_held || (X.direct_ab == 7 && X.direct_ab_off))
        return;
    memset(&bd, 0, sizeof bd);
    if (!vr_core_beam_depth(&bd))
        bd.units_a_metre = 0.0f;        /* no test (vr_laser_depth 0, or no world projection yet) */
    for (beam = 0; beam < 2; beam++) {
        int any = 0;
        if (!vr_core_laser(beam, &la, &lb))
            continue;
        for (e = 0; e < 2; e++) {
            float *c = corner + 16 * e;
            if (beam_clip(e, la, lb, 0.0015, c)) {
                any = 1;
                continue;
            }
            /* Reaching behind this eye: not drawn in it (as before), its
             * four corners one point. */
            for (k = 0; k < 4; k++) {
                c[k * 4 + 0] = c[k * 4 + 1] = c[k * 4 + 2] = 0.0f;
                c[k * 4 + 3] = 1.0f;
            }
        }
        if (!any)
            continue;
        if (!vr_draw_beam_scene(rtv, dsv, w, h, corner, red, &bd)) {
            if (!drawn)
                return;                 /* (nothing drawn: afterwards, as before) */
            break;
        }
        drawn = 1;
    }
    X.laser_in_scene = 1;
    if (drawn) {
        X.laser_frames_scene++;
        if (!said++)
            LOGF("[VR] the laser sight drawn into the eyes' own pass at the title's present "
                 "(vr_laser_in_scene), %ux%u, depth %s\n", w, h,
                 bd.units_a_metre > 0.0f ? "tested against the scene's" : "not tested");
    }
}

static void present_title_frame(int stereo, const VrWheelView *wv, int dumping)
{
    /* The laser sight already in the scene (vr_rt_scene_laser): none below;
     * or drawn below. */
    int laser_in = X.laser_in_scene, laser_after = 0;
    Chain *c[MAX_OUT];
    uint32_t idx[MAX_OUT], cw[MAX_OUT], ch[MAX_OUT], rw[MAX_OUT], rh[MAX_OUT];
    RhiView *dst[MAX_OUT];
    int straight[MAX_OUT];
    int n = 0, i, ey;
    UINT sw, sh, pw = 0, ph = 0;
    RhiView *src;
    /* Drawn straight to the headset (direct_next): the eyes' pictures are
     * the layers of the image the frame was drawn into; nothing to copy,
     * only the laser and the vignette to draw onto them. */
    int direct = stereo && X.direct.in && X.direct.held;
    int direct_was_in = direct;
    /* A copied frame that was drawn into a part (dynres_on_copies): the
     * part goes onto the same part of each eye's image, and that part is
     * what the headset shows. */
    int part_copy = 0, eyes_copied = 0;
    /* The scope's view copied out of a frame drawn straight (lens_copy), and
     * the share of its image the view fills. */
    RhiView *lens_src = NULL;
    float lens_u = 1.0f, lens_v = 1.0f;

    memset(straight, 0, sizeof straight);
    if (direct) {
        for (ey = 0; ey < 2; ey++) {
            dst[n] = X.direct.eye[X.direct.idx][ey];
            idx[n] = X.direct.idx;
            straight[n] = 1;
            c[n++] = &X.chain[SC_EYE0 + ey];    /* which eye: nothing of that chain is used */
        }
        X.direct_frames++;
    } else if (stereo) {
        if ((dst[n] = chain_acquire(&X.chain[SC_EYE0], &idx[n])) != NULL)
            c[n++] = &X.chain[SC_EYE0];
        if ((dst[n] = chain_acquire(&X.chain[SC_EYE1], &idx[n])) != NULL)
            c[n++] = &X.chain[SC_EYE1];
        X.copied_frames++;
    } else if ((dst[n] = chain_acquire(&X.chain[SC_SCREEN], &idx[n])) != NULL) {
        c[n++] = &X.chain[SC_SCREEN];
    }
    if (!stereo && n < MAX_OUT) {
        /* The VR menu's button beside the screen: drawn again only when it
         * lights or goes out (the compositor shows the last image). */
        VrScreenButton sb;
        if (vr_core_screen_button(&sb) && (!X.chain[SC_BUTTON].drawn || X.button_lit != sb.lit) &&
            (dst[n] = chain_acquire(&X.chain[SC_BUTTON], &idx[n])) != NULL) {
            c[n++] = &X.chain[SC_BUTTON];
            X.button_lit = sb.lit;
        }
    }
    if (wv->open && (dst[n] = chain_acquire(&X.chain[SC_WHEEL], &idx[n])) != NULL)
        c[n++] = &X.chain[SC_WHEEL];
    /* The VR menu over a game that goes on (menu_live_begin): its panel is
     * one more of this frame's pictures. The wheel is never open with it. */
    if (X.menu_live && n < MAX_OUT && (dst[n] = chain_acquire(&X.chain[SC_MENU], &idx[n])) != NULL)
        c[n++] = &X.chain[SC_MENU];
    /* The part of the scene this frame was drawn into (dynamic
     * resolution): what an image drawn straight shows, and what a copy
     * takes -- onto the same part of an eye's image when the scene is the
     * eye's size (part_copy: pixel for pixel, and the laser, the lens and
     * the vignette below drawn into that part, as on an image drawn
     * straight), else stretched over the whole of it. cw/ch stay the
     * images' whole size. */
    xbox_D3D8SceneActive(&pw, &ph);
    for (i = 0; i < n; i++)
        if (!straight[i] && (c[i] == &X.chain[SC_EYE0] || c[i] == &X.chain[SC_EYE1]))
            eyes_copied++;
    /* (both eyes' images or neither: one shown whole beside one shown in
     * part would be two pictures of different sizes) */
    if (stereo && !direct && eyes_copied == 2 && pw && ph && scene_eye_sized() &&
        (pw < X.chain[SC_EYE0].w || ph < X.chain[SC_EYE0].h)) {
        static int said;
        part_copy = 1;
        if (!said++)
            LOGF("[VR] dynamic resolution: a copied frame drawn into a part too (vr_dynres_copies): "
                 "%ux%u of %ux%u, onto the same part of each eye's image (copied for: %s)\n",
                 pw, ph, X.chain[SC_EYE0].w, X.chain[SC_EYE0].h,
                 X.direct_why ? X.direct_why : "no reason kept");
    }
    for (i = 0; i < n; i++) {
        int part = straight[i] ||
                   (part_copy && (c[i] == &X.chain[SC_EYE0] || c[i] == &X.chain[SC_EYE1]));
        cw[i] = straight[i] ? X.direct.c.w : c[i]->w;
        ch[i] = straight[i] ? X.direct.c.h : c[i]->h;
        rw[i] = part && pw && pw < cw[i] ? pw : cw[i];
        rh[i] = part && ph && ph < ch[i] ? ph : ch[i];
    }
    /* The scope's lens: the scene's third layer, while the scope is up,
     * drawn into each eye's picture (below) where the gun's eyepiece is in
     * it. A layer of its own (a quad) was placed exactly by the compositor
     * while the eyes' picture, gun and all, was turned as if far away, so
     * the two came apart as the head moved. */
    {
        VrScopeView sv;
        vr_core_scope_view(&sv);
        X.lens_on = 0;
        X.lens_eyes = stereo && sv.on && sv.sight != XBOX_VR_SIGHT_DOT && X.views_next >= 3;
        X.dot_eyes = stereo && sv.on && sv.sight == XBOX_VR_SIGHT_DOT;
        if (X.lens_eyes || X.dot_eyes)
            X.lens = sv;
    }
    /* Drawn straight with the lens up: its view copied out of the third
     * layer before the eyes' layers of the same image are drawn into. */
    if (direct && X.lens_eyes) {
        lens_src = lens_copy(pw, ph, &lens_u, &lens_v);
        if (lens_src)
            X.lens_frames++;
    }
    if (dumping)
        dump("eye0");                   /* the left layer: what a readback of the scene reads */
    /* The player's colour settings onto a frame drawn straight, where they
     * lie: before the laser, the vignette and the VR menu's keeping of the
     * picture, as the copy grades before them. A copied frame is graded by
     * its copy. */
    if (direct && X.grade_direct && xbox_D3D8VrSceneGrade()) {
        static int said;
        X.graded_frames++;
        if (!said++)
            LOGF("[VR] colour settings blended onto a frame drawn straight to the headset "
                 "(vr_grade_direct): no copy onto its images for them\n");
    }
    /* The VR menu opened with this frame: its left eye kept in the device's
     * own scene now (the menu's screenshot reads the screen), before the
     * vignette is drawn onto the eyes -- as on the copy path, where it only
     * ever reached the headset's images. The overlays below draw to the
     * image's own eye views, not to the scene target. */
    if (direct && vr_core_menu_open() && X.direct.in &&
        (!xbox_vr_menu_redrawing() || vr_core_menu_shot_pending())) {
        xbox_D3D8VrSceneTarget(NULL, NULL, NULL, 1);
        X.direct.in = 0;
    }
    for (i = 0; i < n; i++) {
        D3D8DisplayFit fit;
        if (c[i] == &X.chain[SC_WHEEL]) {
            vr_draw_wheel(dst[i], cw[i], wv);
            continue;
        }
        if (c[i] == &X.chain[SC_MENU]) {
            VrMenuView mv;
            vr_core_menu_view(&mv);
            vr_draw_menu(dst[i], cw[i], ch[i], &mv);
            continue;
        }
        if (c[i] == &X.chain[SC_LENS]) {
            vr_draw_lens(xbox_D3D8VrSceneLayerView(2, &sw, &sh), dst[i], cw[i]);
            continue;
        }
        if (c[i] == &X.chain[SC_BUTTON]) {
            vr_draw_screen_button(dst[i], cw[i], ch[i], vr_draw_menu_scale_size(X.chain[SC_MENU].h), X.button_lit);
            continue;
        }
        if (!straight[i]) {
            src = xbox_D3D8VrSceneLayerView(c[i] == &X.chain[SC_EYE1] ? 1 : 0, &sw, &sh);
            if (!src)
                continue;
            fit.x = 0;
            fit.y = 0;
            fit.w = cw[i];
            fit.h = ch[i];
            if (c[i] == &X.chain[SC_EYE0] || c[i] == &X.chain[SC_EYE1]) {
                UINT tw = 0, th = 0;
                if (part_copy) {
                    /* The part and the 8 pixels the scene was cleared in
                     * round it (xbox_D3D8SetSceneActive: what the headset's
                     * filter meets at the part's edge), onto the same
                     * pixels of the eye's image; nothing else of the image
                     * is touched or stored. */
                    tw = pw + 8 < cw[i] ? pw + 8 : cw[i];
                    th = ph + 8 < ch[i] ? ph + 8 : ch[i];
                    fit.w = tw;
                    fit.h = th;
                }
                rhi_image_set_render_extent(c[i]->img[idx[i]], tw, th);    /* 0: the whole of it */
                d3d8_display_resolve_part(src, sw, sh, part_copy ? tw : pw, part_copy ? th : ph,
                                          dst[i], fit);
            } else {
                d3d8_display_resolve_part(src, sw, sh, pw, ph, dst[i], fit);
            }
        }
        /* The laser sight (the VR menu's GUN page), into each eye's image:
         * before the scope's lens, which covers it, so it is not seen
         * through the scope (it runs from the muzzle along the aim, through
         * the middle of the lens). One beam a gun: the off hand's too while
         * it holds the second of a pair (vr_core_laser). Not when the
         * beams went into the scene's own pass (vr_rt_scene_laser). */
        if (stereo && !laser_in && (c[i] == &X.chain[SC_EYE0] || c[i] == &X.chain[SC_EYE1])) {
            VrV3 la, lb;
            float corner[16];
            static const float red[4] = { 1.0f, 0.08f, 0.05f, 0.85f };
            int beam;
            for (beam = 0; beam < 2; beam++) {
                if (vr_core_laser(beam, &la, &lb) &&
                    beam_clip(c[i] == &X.chain[SC_EYE1] ? 1 : 0, la, lb, 0.0015, corner)) {
                    laser_after = 1;
                    /* Hidden wherever the scene is nearer than it: the walls,
                     * an enemy, the gun it comes out of. */
                    VrBeamDepth bd, *bdp = NULL;
                    UINT dw = 0, dh = 0;
                    memset(&bd, 0, sizeof bd);
                    bd.depth = xbox_D3D8VrSceneDepthView(&dw, &dh);
                    if (bd.depth && dw && dh && cw[i] && ch[i] && vr_core_beam_depth(&bd)) {
                        bd.layer = c[i] == &X.chain[SC_EYE1] ? 1 : 0;
                        bd.scale_x = (float)dw / (float)cw[i];
                        bd.scale_y = (float)dh / (float)ch[i];
                        bdp = &bd;
                    }
                    vr_draw_beam_eye(dst[i], rw[i], rh[i], corner, red, bdp);
                }
            }
        }
        if (X.lens_eyes && (c[i] == &X.chain[SC_EYE0] || c[i] == &X.chain[SC_EYE1])) {
            float corner[16];
            UINT lw = 0, lh = 0;
            /* (the comfort vignette comes after the lens, below) */
            RhiView *layer = straight[i] ? lens_src : xbox_D3D8VrSceneLayerView(2, &lw, &lh);
            if (layer && straight[i] && lens_clip(c[i] == &X.chain[SC_EYE1] ? 1 : 0, &X.lens, corner)) {
                /* Drawn straight: from the view copied out (lens_copy). */
                vr_draw_lens_eye(layer, dst[i], rw[i], rh[i], corner, lens_u, lens_v,
                                 X.lens.sight == XBOX_VR_SIGHT_SQUARE);
            } else if (layer && !straight[i] && lens_clip(c[i] == &X.chain[SC_EYE1] ? 1 : 0, &X.lens, corner)) {
                /* The scope's view is the top-left corner of its layer
                 * (vr_core_scope_rect of each side) -- of the part of it
                 * that was drawn into, when the frame was drawn into a
                 * part: the viewport that puts it in the corner is the
                 * part's. */
                float ux = (float)vr_core_scope_rect(), uy = ux;
                if (pw && lw && pw < lw)
                    ux *= (float)pw / (float)lw;
                if (ph && lh && ph < lh)
                    uy *= (float)ph / (float)lh;
                vr_draw_lens_eye(layer, dst[i], rw[i], rh[i], corner, ux, uy,
                                 X.lens.sight == XBOX_VR_SIGHT_SQUARE);
            }
        }
        if (X.dot_eyes && (c[i] == &X.chain[SC_EYE0] || c[i] == &X.chain[SC_EYE1])) {
            float corner[16], seen;
            if (sight_dot_clip(c[i] == &X.chain[SC_EYE1] ? 1 : 0, &X.lens, corner, &seen)) {
                float red[4] = { 1.0f, 0.10f, 0.06f, 0.0f };
                red[3] = 0.95f * seen;
                vr_draw_sight_dot(dst[i], rw[i], rh[i], corner, red);
            }
        }
        /* The comfort vignette (the VR menu's COMFORT VIGNETTE), round the
         * point each eye looks straight ahead at (its lens's field of view
         * is off-centre). */
        if (stereo && (c[i] == &X.chain[SC_EYE0] || c[i] == &X.chain[SC_EYE1])) {
            double in_r, out_r, s = vr_core_vignette(&in_r, &out_r);
            int e = c[i] == &X.chain[SC_EYE1] ? 1 : 0;
            double tl = tan(X.views[e].fov.angleLeft), tr = tan(X.views[e].fov.angleRight);
            double tu = tan(X.views[e].fov.angleUp), td = tan(X.views[e].fov.angleDown);
            if (s > 0.0 && tr - tl > 1e-4 && tu - td > 1e-4) {
                float centre[2];
                centre[0] = (float)(-tl / (tr - tl));
                centre[1] = (float)(tu / (tu - td));
                vr_draw_vignette(dst[i], rw[i], rh[i], centre, (float)s, (float)in_r,
                                 (float)out_r);
            }
        }
        /* The menu pointer's dot, onto the virtual screen. */
        if (c[i] == &X.chain[SC_SCREEN]) {
            float pu, pv;
            if (vr_core_pointer(&pu, &pv)) {
                static const float white[4] = { 1.0f, 1.0f, 1.0f, 0.95f };
                float corner[16], cx = 2.0f * pu - 1.0f, cy = 1.0f - 2.0f * pv;
                float rx = 2.0f * 11.0f / (float)cw[i], ry = 2.0f * 11.0f / (float)ch[i];
                int k;
                for (k = 0; k < 4; k++) {
                    corner[k * 4 + 0] = cx + ((k & 1) ? rx : -rx);
                    corner[k * 4 + 1] = cy + ((k >> 1) ? -ry : ry);
                    corner[k * 4 + 2] = 0.0f;
                    corner[k * 4 + 3] = 1.0f;
                }
                vr_draw_dot(dst[i], cw[i], ch[i], corner, white);
            }
        }
    }
    if (laser_after)
        X.laser_frames_after++;
    X.laser_in_scene = 0;
    {
        /* SpaceWarp's motion vectors and depth (the probe: none, and far). */
        Chain *sc[4];
        uint32_t si[4];
        int ns = 0, e;
        unsigned hud_drawn = 0;

        if (sw_frame_wanted(stereo) && sw_make()) {
            static const float none[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            VrSwCam cam_now;
            vr_core_sw_camera(&cam_now);
            for (e = 0; e < 2; e++) {
                RhiView *mv, *dv;
                if (!(mv = chain_acquire(&X.sw_mv[e], &si[ns])))
                    break;
                sc[ns++] = &X.sw_mv[e];
                if (!(dv = chain_acquire(&X.sw_depth[e], &si[ns])))
                    break;
                sc[ns++] = &X.sw_depth[e];
                rhi_clear_color(mv, none);
                rhi_clear_depth(dv, RHI_CLEAR_DEPTH | RHI_CLEAR_STENCIL, 1.0f, 0);
                if (vr_core_spacewarp() >= 2)
                    sw_vectors(e, mv, dv, &cam_now);
            }
            X.sw_prev_time = X.last_display;
            X.sw_cam_prev = cam_now;
            X.sw_cam_prev_ok = 1;
        }
        if (direct_was_in) {
            /* The device's own scene back before the image is the runtime's
             * (already, if the VR menu opened with this frame, above). */
            xbox_D3D8VrSceneTarget(NULL, NULL, NULL, 0);
            X.direct.in = 0;
            rhi_vulkan_external_ready(X.direct.c.img[X.direct.idx]);
        }
        /* The HUD's own layer: its draws finished (the side list) and its
         * image made ready with the others when anything went into it; held
         * for the next frame when nothing did. */
        if (X.hud_held && (hud_drawn = xbox_D3D8VrHudLayerEnd()) != 0)
            rhi_vulkan_external_ready(X.chain[SC_LAYER].img[X.hud_idx]);
        for (i = 0; i < n; i++)
            if (!straight[i])
                rhi_vulkan_external_ready(c[i]->img[idx[i]]);
        for (e = 0; e < ns; e++)
            rhi_vulkan_external_ready(sc[e]->img[si[e]]);
        rhi_vulkan_flush_frame();
        for (i = 0; i < n; i++) {
            XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
            if (straight[i])
                continue;
            p_xrReleaseSwapchainImage(c[i]->sc, &ri);
            c[i]->drawn = 1;
        }
        if (direct_was_in) {
            XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
            p_xrReleaseSwapchainImage(X.direct.c.sc, &ri);
            X.direct.c.drawn = 1;
            X.direct.held = 0;
        }
        if (stereo) {
            X.eyes_direct = direct;
            X.shown_w = X.shown_h = 0;
            if ((direct && pw && ph && (pw < X.direct.c.w || ph < X.direct.c.h)) || part_copy) {
                X.shown_w = pw;
                X.shown_h = ph;
            }
        }
        for (e = 0; e < ns; e++) {
            XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
            p_xrReleaseSwapchainImage(sc[e]->sc, &ri);
            sc[e]->drawn = 1;
        }
        X.sw_ready = ns == 4;
        if (hud_drawn) {
            XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
            p_xrReleaseSwapchainImage(X.chain[SC_LAYER].sc, &ri);
            X.chain[SC_LAYER].drawn = 1;
            X.hud_held = 0;
            X.hud_frames++;
        }
        {
            /* What the frame's quads show: the pieces drawn and placed. */
            VrHudPiece pc[VR_HUD_PIECES];
            unsigned placed = vr_core_hud_pieces(pc);
            X.hud_shown = stereo ? hud_drawn & placed : 0;
            if (X.hud_shown)
                memcpy(X.hud_piece, pc, sizeof pc);
        }
    }
}

/* ── Drawn straight to the headset ──
 *
 * A stereo title frame is drawn into one of the runtime's own images (a
 * layered swap chain the scene's size and layers, sRGB for the compositor,
 * drawn through UNORM views as the eyes' chains are) instead of the
 * renderer's scene target, so the copy of each eye onto the headset's
 * images goes. That copy was 2.8 ms of the GPU's 16 a title frame on the
 * Quest 3: two full-screen passes, a picture read and another of the same
 * size written, which left no room for SpaceWarp's own work. The
 * image for the next frame is acquired as a title frame ends (direct_next)
 * and handed back once shown (present_title_frame). Copied as before when
 * the copy has work of its own -- the title's gamma ramp or the VISUALS
 * grade, the scope's lens (it reads the scene's third layer, the same
 * image), anti-aliasing (the runtime's images are not drawn with more
 * samples than they hold) -- and in the VR menu. vr_direct 0: always
 * copied. */
static int direct_make(void)
{
    Direct *d = &X.direct;
    XrSwapchainCreateInfo ci = { XR_TYPE_SWAPCHAIN_CREATE_INFO };
    XrVulkanSwapchainCreateInfoMETA mi = { XR_TYPE_VULKAN_SWAPCHAIN_CREATE_INFO_META };
    XrVulkanSwapchainFormatListCreateInfoKHR fl;
    XrSwapchainImageVulkan2KHR imgs[MAX_IMAGES];
    XrResult r;
    UINT w, h;
    int layers, samples;
    uint32_t n = 0, i, l;

    if (d->made)
        return d->made > 0;
    if (!xbox_D3D8VrSceneShape(&w, &h, &layers, &samples))
        return 0;                       /* no layered scene yet: asked again */
    d->made = -1;
    if (layers < 2 || layers > DIRECT_LAYERS || (samples > 1 && !X.has_vk_sc_meta)) {
        LOGF("[VR] drawn straight to the headset: not with this scene (%d layers, %d samples%s): "
             "copied onto its images\n", layers, samples,
             samples > 1 && !X.has_vk_sc_meta ? "; no XR_META_vulkan_swapchain_create_info" : "");
        return 0;
    }
    if (samples > 1) {
        /* Anti-aliasing, as the renderer's own scene has it: drawn with more
         * samples into an image of one, resolved within each tile as a scope
         * ends (VK_EXT_multisampled_render_to_single_sampled), which needs
         * the flag on the image -- the runtime's, so asked of the runtime. */
        mi.additionalCreateFlags = VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT;
        ci.next = &mi;
    }
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
                    XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
                    XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT;
    ci.format = X.sc_format;
    ci.sampleCount = 1;
    ci.width = w;
    ci.height = h;
    ci.faceCount = 1;
    ci.arraySize = (uint32_t)layers;
    ci.mipCount = 1;
    chain_format_list(&ci, &fl);
    if (XR_FAILED(r = p_xrCreateSwapchain(X.session, &ci, &d->c.sc))) {
        LOGF("[VR] drawn straight to the headset: no %ux%u swap chain of %d layers%s (%d): "
             "copied onto its images\n", w, h, layers,
             samples > 1 ? " for anti-aliasing" : "", (int)r);
        d->c.sc = XR_NULL_HANDLE;
        return 0;
    }
    for (i = 0; i < MAX_IMAGES; i++) {
        memset(&imgs[i], 0, sizeof imgs[i]);
        imgs[i].type = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR;
    }
    if (XR_FAILED(p_xrEnumerateSwapchainImages(d->c.sc, MAX_IMAGES, &n,
                                               (XrSwapchainImageBaseHeader *)imgs)) || !n) {
        LOGF("[VR] drawn straight to the headset: its images not listed: copied onto the "
             "headset's images\n");
        return 0;
    }
    for (i = 0; i < n; i++) {
        RhiViewDesc vd;
        /* sRGB for the compositor, written through UNORM views: the title's
         * colours are already the screen's (gamma-encoded) values. */
        d->c.img[i] = rhi_vulkan_wrap_image((uint64_t)(uintptr_t)imgs[i].image, (uint32_t)X.sc_format,
                                            RHI_FORMAT_R8G8B8A8_UNORM, w, h, (uint32_t)layers);
        if (!d->c.img[i] || (samples > 1 && !rhi_vulkan_image_set_msrtss(d->c.img[i], (uint32_t)samples)))
            break;
        memset(&vd, 0, sizeof vd);
        vd.format = RHI_FORMAT_R8G8B8A8_UNORM;
        vd.dim = RHI_VIEW_DIM_2D_ARRAY;
        vd.mip_count = 1;
        vd.layer_count = (uint32_t)layers;
        d->c.rtv[i] = rhi_view_create(d->c.img[i], RHI_VIEW_RENDER_TARGET, &vd);
        vd.dim = RHI_VIEW_DIM_2D;
        vd.layer_count = 1;
        for (l = 0; l < (uint32_t)layers; l++) {
            vd.base_layer = l;
            d->layer[i][l] = rhi_view_create(d->c.img[i], RHI_VIEW_SAMPLED, &vd);
            if (l < 2)
                d->eye[i][l] = rhi_view_create(d->c.img[i], RHI_VIEW_RENDER_TARGET, &vd);
        }
        if (!d->c.rtv[i] || !d->layer[i][0] || !d->layer[i][1] || !d->eye[i][0] || !d->eye[i][1] ||
            (layers > 2 && !d->layer[i][2]) || (layers > 3 && !d->layer[i][3]))
            break;
    }
    if (i < n) {
        LOGF("[VR] drawn straight to the headset: its images could not be wrapped: copied onto "
             "the headset's images\n");
        return 0;
    }
    d->c.w = w;
    d->c.h = h;
    d->c.count = n;
    d->layers = (uint32_t)layers;
    d->samples = (uint32_t)samples;
    d->made = 1;
    LOGF("[VR] drawn straight to the headset: %u images of %ux%u, %d layers%s (no copies onto "
         "its images)\n", n, w, h, layers, samples > 1 ? (samples == 4 ? ", 4x MSAA" : ", 2x MSAA") : "");
    return 1;
}

/* Why the next stereo frame is to be copied rather than drawn straight to
 * the headset; NULL when it can be drawn straight. */
static const char *direct_not(void)
{
    UINT w, h;
    int layers, samples;

    if (!X.direct_on)
        return "vr_direct 0";
    if (X.direct_ab == 1 && X.direct_ab_off)
        return "vr_ab (this window copied, to compare)";
    if (X.direct.made < 0)
        return "no swap chain for it";
    if (vr_core_menu_open() && !xbox_vr_menu_redrawing())
        return "the VR menu";
    /* The scope's lens reads the scene's third layer. Drawn straight, that
     * layer is in the same image as the eyes the lens is drawn into, so its
     * corner is copied out first (lens_copy, vr_lens_direct; with any gun
     * that zooms in hand the scope is up, and every frame was copied,
     * 2.2-2.8 ms of the GPU a title frame against 0.1-0.6 drawn straight --
     * Siberia starts with the sniper rifle). Copied as before with
     * vr_lens_direct 0, or a swap chain of fewer layers. */
    if (X.views_next >= 3 &&
        (!X.lens_direct || X.lens_failed || (X.direct.made > 0 && X.direct.layers < 3)))
        return "the scope's lens (it reads the scene's third layer)";
    /* The player's colour settings: BRIGHTNESS, CONTRAST and WARMTH are
     * blended onto a frame drawn straight (present_title_frame,
     * xbox_D3D8VrSceneGrade; vr_grade_direct 0: copied for, as before).
     * COLOUR and GAMMA need the picture read, and so does a title's gamma
     * ramp: the copy does those. */
    if (X.grade_direct ? d3d8_display_needs_copy() : !d3d8_display_passthrough())
        return X.grade_direct ? "a COLOUR or GAMMA setting, or the title's gamma ramp"
                              : "a colour grade or the title's gamma ramp";
    if (xbox_D3D8VrSceneShape(&w, &h, &layers, &samples)) {
        if (samples > 1 && !X.has_vk_sc_meta)
            return "anti-aliasing (the runtime cannot make its images for it)";
        /* Half as tall again as the eye or more: the copy's box filter
         * brings it down (d3d8_display_resolve); the compositor would
         * sample it with no filter for that, and it would shimmer. */
        if (X.eye_h && h * 2 >= X.eye_h * 3)
            return "supersampling (the copy filters it down to the eye's size)";
        if (X.direct.made > 0 &&
            (w != X.direct.c.w || h != X.direct.c.h || (uint32_t)layers != X.direct.layers ||
             (uint32_t)samples != X.direct.samples))
            return "the scene's size or anti-aliasing changed after its swap chain was made";
    }
    return NULL;
}

/* The scope's view, the top-left corner of the scene's third layer
 * (vr_core_scope_rect of each side, of the part drawn into), copied out of
 * a frame drawn straight to the headset into an image of its own, for the
 * lens to be drawn from into the eyes' layers of that same image: about a
 * seventh of a layer's pixels, where the copy of both eyes was all of
 * theirs. The image is made the first time, at the corner's whole size.
 * NULL when it cannot be: the lens is left out of this frame, and the next
 * ones with it are copied as before (lens_failed). */
static RhiView *lens_copy(UINT pw, UINT ph, float *u, float *v)
{
    UINT lw = X.direct.c.w, lh = X.direct.c.h, iw, ih, cw, ch;
    double s = vr_core_scope_rect();
    RhiView *src = X.direct.layers >= 3 ? X.direct.layer[X.direct.idx][2] : NULL;

    if (!src || !lw || !lh || X.lens_failed)
        return NULL;
    /* Allocate once for the largest lens. Changing the projected size
     * only changes the copied rectangle and its sampling coordinates. */
    iw = (UINT)ceil(0.375 * (double)lw);
    ih = (UINT)ceil(0.375 * (double)lh);
    if (X.lens_img && (X.lens_iw != iw || X.lens_ih != ih)) {
        rhi_view_destroy(X.lens_rtv);
        rhi_view_destroy(X.lens_srv);
        rhi_image_destroy(X.lens_img);
        X.lens_img = NULL;
        X.lens_rtv = X.lens_srv = NULL;
    }
    if (!X.lens_img) {
        RhiImageDesc d;
        RhiViewDesc vd;
        memset(&d, 0, sizeof d);
        d.type = RHI_IMAGE_2D;
        d.width = iw;
        d.height = ih;
        d.depth = 1;
        d.mip_levels = 1;
        d.format = RHI_FORMAT_R8G8B8A8_UNORM;
        d.samples = 1;
        d.usage = RHI_USAGE_DEFAULT;
        d.bind = RHI_BIND_SAMPLED | RHI_BIND_RENDER_TARGET;
        memset(&vd, 0, sizeof vd);
        vd.format = RHI_FORMAT_R8G8B8A8_UNORM;
        vd.dim = RHI_VIEW_DIM_2D;
        vd.mip_count = 1;
        vd.layer_count = 1;
        if (!(X.lens_img = rhi_image_create(&d, NULL)) ||
            !(X.lens_rtv = rhi_view_create(X.lens_img, RHI_VIEW_RENDER_TARGET, &vd)) ||
            !(X.lens_srv = rhi_view_create(X.lens_img, RHI_VIEW_SAMPLED, &vd))) {
            rhi_view_destroy(X.lens_rtv);
            rhi_view_destroy(X.lens_srv);
            rhi_image_destroy(X.lens_img);
            X.lens_img = NULL;
            X.lens_rtv = X.lens_srv = NULL;
            X.lens_failed = 1;
            LOGF("[VR] scope's lens: no image to copy its view into; frames with it are copied onto "
                 "the headset's images\n");
            return NULL;
        }
        X.lens_iw = iw;
        X.lens_ih = ih;
        LOGF("[VR] scope's lens: drawn straight to the headset too, its view copied out (%ux%u of "
             "the third layer's %ux%u)\n", iw, ih, lw, lh);
    }
    cw = (UINT)ceil(s * (double)(pw && pw < lw ? pw : lw));
    ch = (UINT)ceil(s * (double)(ph && ph < lh ? ph : lh));
    cw = cw > iw ? iw : cw;
    ch = ch > ih ? ih : ch;
    if (!vr_draw_corner(src, X.lens_rtv, cw, ch, (float)cw / (float)lw, (float)ch / (float)lh)) {
        X.lens_failed = 1;
        LOGF("[VR] scope's lens: its view could not be copied out; frames with it are copied onto "
             "the headset's images\n");
        return NULL;
    }
    *u = (float)cw / (float)iw;
    *v = (float)ch / (float)ih;
    return X.lens_srv;
}

/* As a title frame ends: the image the next one is drawn into, when it is
 * to be in stereo and can be drawn straight; else the renderer's own scene
 * (with the frame just drawn kept in it, if it was drawn into an image of
 * the headset's that is still held: a frame shown on the virtual screen). */
static void direct_next(void)
{
    Direct *d = &X.direct;
    const char *why = NULL;
    int want = xbox_vr_single_pass() && xbox_vr_mode() == XBOX_VR_MODE_STEREO;

    X.next_stereo = want;               /* for dynres_on_copies: copied or not, the eyes' own frame */
    if (want && !(why = direct_not()) && !direct_make())
        why = d->made < 0 ? "no swap chain for it" : "the scene not made yet";
    if (!want || why) {
        /* Not wanted: the frame just shown was on the virtual screen, and the
         * title says the next one's mode only after this (its present), so
         * the first stereo frame after one is drawn into the renderer's own
         * scene and copied. */
        X.direct_why = why ? why : "the first frame after the virtual screen";
        if (d->in) {
            xbox_D3D8VrSceneTarget(NULL, NULL, NULL, 1);
            d->in = 0;
        }
        return;
    }
    if (!d->held) {
        if (!chain_acquire(&d->c, &d->idx)) {
            X.direct_why = "its image not acquired";
            return;
        }
        d->held = 1;
    }
    if (!d->in) {
        if (!xbox_D3D8VrSceneTarget(d->c.img[d->idx], d->c.rtv[d->idx], d->layer[d->idx], 0)) {
            X.direct_why = "the renderer would not take it";
            return;
        }
        d->in = 1;
    }
}

/* As a title frame ends, after direct_next: the HUD's own layer for the
 * next one (vr_core.c, "the HUD's own layer"). An image of its swap chain,
 * made the first time it is wanted, is held for the title's HUD draws to go
 * into (xbox_D3D8VrHudLayer) and handed back with the frame's other images
 * once something went into it (present_title_frame). Wanted in stereo
 * single pass with the HUD page's HUD DRAWN on its own layer; otherwise the
 * HUD is drawn into the eyes, as before. */
static void hud_layer_next(void)
{
    Chain *c = &X.chain[SC_LAYER];
    int want = xbox_vr_single_pass() && xbox_vr_mode() == XBOX_VR_MODE_STEREO && vr_core_hud_layer_wanted();

    /* A title frame not shown (no present): what it drew goes under the
     * next one's clear. */
    if (X.hud_held)
        (void)xbox_D3D8VrHudLayerEnd();
    if (!want) {
        if (X.hud_held) {
            /* Given back unshown; nothing of it is shown again. */
            chain_release(c, X.hud_idx);
            X.hud_held = 0;
            X.hud_shown = 0;
        }
        return;
    }
    if (!X.hud_made) {
        X.hud_made = make_chain(c, VR_HUD_LAYER_W, VR_HUD_LAYER_H) ? 1 : -1;
        if (X.hud_made > 0)
            LOGF("[VR] the HUD's own layer: a %ux%u swap chain, its pieces shown as quads\n",
                 (unsigned)VR_HUD_LAYER_W, (unsigned)VR_HUD_LAYER_H);
        else
            LOGF("[VR] the HUD's own layer: no swap chain for it; the HUD stays in the eyes\n");
    }
    if (X.hud_made < 0)
        return;
    if (!X.hud_held) {
        if (!chain_acquire(c, &X.hud_idx))
            return;
        X.hud_held = 1;
    }
    xbox_D3D8VrHudLayer(c->rtv[X.hud_idx], c->w, c->h);
}

/* ── Application SpaceWarp: the probe ──
 *
 * RECOMP_VR_SPACEWARP_PROBE=1: with the title held to 60 at 120 Hz in
 * stereo (not scoped, not in the VR menu), each title frame's projection
 * views carry XrCompositionLayerSpaceWarpInfoFB with motion vectors of none
 * and depth at far: the runtime then paces the app at half the display's
 * rate and makes the frame between (GoldenEye VR's, measured: the period it
 * reports doubles). That proves the plumbing, the pacing and the cost
 * before any vectors are drawn. The images are made at the size the runtime
 * recommends, one chain an eye, the first time they are wanted; anything
 * refused turns the probe off for the session, never VR. */
static int sw_frame_wanted(int stereo)
{
    /* A scope's lens in the eyes' pictures: SpaceWarp was left out then
     * (since its first version), and the frame loop held the title to 60
     * itself, in the display's 120 Hz slots. In the headset that was the
     * stutter of Siberia's start, where the player aims through the sniper
     * rifle's scope (no anti-aliasing): with the scope up 0 of 301 title
     * frames chained, 15 to 70 of every 300 shown a slot early or late; with
     * it down, every frame chained and every one on time, with the GPU as
     * busy or busier. Mode 1's frame between two is the last picture
     * turned for the head, no motion in it -- what the compositor makes of
     * a picture the loop shows again -- so the lens is no different in it.
     * Mode 2's vectors know nothing of the lens: left out there as before.
     * vr_sw_scope 0 (RECOMP_VR_SW_SCOPE) leaves mode 1 out too. */
    static int scope = -1;
    if (scope < 0)
        scope = recomp_config_bool("RECOMP_VR_SW_SCOPE", "vr_sw_scope", 1);
    /* Only with the title held to half the display's rate (60 at 120 Hz):
     * the one case the runtime's halving makes even, and the one the early
     * slots' test below reads right. */
    return X.sw_probe && vr_core_spacewarp() && X.has_sw && !X.sw_dead && stereo && X.even &&
           !xbox_vr_world_paced() &&
           X.refresh >= 115.0f && fabsf(X.refresh - 2.0f * (float)X.title_rate) < 2.0f &&
           (!X.lens_eyes || (scope && vr_core_spacewarp() == 1)) && !vr_core_menu_open();
}

static int sw_make(void)
{
    int64_t *formats;
    uint32_t nf = 0, i;
    int e, ok = 1;
    RhiFormat dview;

    if (X.sw_made)
        return X.sw_made > 0;
    X.sw_made = -1;
    if (XR_FAILED(p_xrEnumerateSwapchainFormats(X.session, 0, &nf, NULL)) || !nf ||
        !(formats = (int64_t *)calloc(nf, sizeof *formats)))
        return 0;
    if (XR_FAILED(p_xrEnumerateSwapchainFormats(X.session, nf, &nf, formats)))
        nf = 0;
    for (i = 0; i < nf; i++) {
        if (formats[i] == VK_FORMAT_R16G16B16A16_SFLOAT)
            X.sw_mv_format = formats[i];
        if (formats[i] == VK_FORMAT_D24_UNORM_S8_UINT ||
            (formats[i] == VK_FORMAT_D32_SFLOAT && !X.sw_depth_format))
            X.sw_depth_format = formats[i];
    }
    free(formats);
    if (!X.sw_mv_format || !X.sw_depth_format) {
        LOGF("[VR] spacewarp: no %s swap chain: off\n", !X.sw_mv_format ? "RGBA16F" : "depth");
        X.sw_dead = 1;
        return 0;
    }
    dview = X.sw_depth_format == VK_FORMAT_D24_UNORM_S8_UINT ? RHI_FORMAT_D24_UNORM_S8_UINT
                                                             : RHI_FORMAT_D32_FLOAT;
    for (e = 0; e < 2 && ok; e++)
        ok = make_chain_as(&X.sw_mv[e], X.sw_w, X.sw_h, X.sw_mv_format,
                           XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
                           XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT, RHI_FORMAT_R16G16B16A16_FLOAT, 0) &&
             make_chain_as(&X.sw_depth[e], X.sw_w, X.sw_h, X.sw_depth_format,
                           XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
                           XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT, dview, 1);
    if (!ok) {
        LOGF("[VR] spacewarp: its swap chains could not be made: off\n");
        X.sw_dead = 1;
        return 0;
    }
    X.sw_made = 1;
    LOGF("[VR] spacewarp: motion vectors and depth %ux%u an eye (RGBA16F, %s)\n", X.sw_w, X.sw_h,
         X.sw_depth_format == VK_FORMAT_D24_UNORM_S8_UINT ? "D24S8" : "D32F");
    return 1;
}

/* xrWaitFrame for a title frame: it sleeps until the headset wants the next
 * frame, often most of one, and the title's other threads (its sound, its
 * loading) wait for the guest lock meanwhile unless it is let go, as every
 * wait of the renderer's does (rhi_wait_begin). Not while the VR menu holds
 * the game (menu_pause): there nothing of it is to run. */
static XrResult wait_frame(XrFrameWaitInfo *wi, XrFrameState *fs)
{
    int h = rhi_wait_begin();
    XrResult r = p_xrWaitFrame(X.session, wi, fs);
    rhi_wait_end(h);
    return r;
}

static void ls_frame(XrTime displayed, int stereo, int rate);

static void single_pass_frame(int frames)
{
    static int read;
    if (!read) {
        read = 1;
        X.skip_late = recomp_config_bool("RECOMP_VR_SKIP_LATE", "vr_skip_late", 1);
        /* The title held to 60 frames a second: TimeSplitters 2 moves its
         * world a tick for every frame it draws (at least one, 0x0034889C),
         * so drawn at 70-92 a second its enemies ran 15-50% fast (seen in
         * the headset). An earlier grid at 120 Hz only (vr_even_frames) was
         * turned off as smeared, while the title's frames took 9-16 ms and
         * many were shown three times. */
        {
            const char *v = recomp_config_lookup("RECOMP_VR_TITLE_RATE", "vr_title_rate");
            X.title_rate = v && *v ? atoi(v) : 60;
            if (X.title_rate < 0 || X.title_rate > 240)
                X.title_rate = 60;
            if (recomp_config_bool("RECOMP_VR_EVEN_FRAMES", "vr_even_frames", 0) && !X.title_rate)
                X.title_rate = 60;
            X.even = X.title_rate > 0;
            LOGF("[VR] the title's frames held to %d a second%s\n", X.title_rate,
                 X.title_rate ? "" : " (not held: as fast as the headset takes them)");
        }
        /* The headset's frame waited for and begun before the title draws
         * (below). Off: on the Quest the wait holds until the frame before
         * has been taken for display, so asked first it put that frame's GPU
         * work before this one's drawing, in a row (62-70 frames a second
         * at 120 Hz); asked after the drawing, the two overlap. */
        X.ahead_on = recomp_config_bool("RECOMP_VR_AHEAD", "vr_ahead", 0);
    }
    /* A title that keeps its world at its own pace while drawn faster
     * (xbox_vr_set_world_paced: frames between its world's steps drawn with
     * the head as it is now) is not held: held to 60 at 120 Hz, every other
     * headset frame showed the last picture again and the head's motion
     * smeared (seen twice). */
    X.even = X.title_rate > 0 && !xbox_vr_world_paced();
    {
        static int was = -1;
        int paced = xbox_vr_world_paced();
        if (paced != was) {
            was = paced;
            if (paced)
                LOGF("[VR] the title keeps its world's pace itself: each frame shown as soon "
                     "as it is ready\n");
            else
                LOGF("[VR] the title's frames held to %d a second\n", X.title_rate);
        }
        if (paced)
            X.paced_frames++;
    }
    /* The mode the frame was drawn in: the title sets it after each present,
     * for the frame after. Stereo only with the eyes it was drawn for. */
    int stereo = xbox_vr_mode() == XBOX_VR_MODE_STEREO && X.have_views;
    int k, dumping = stereo && dump_now();

    if (stereo != X.last_stereo) {
        LOGF("[VR] %s\n", stereo ? "stereo" : "virtual screen");
        X.last_stereo = stereo;
    }
    /* A title frame that took longer than one headset frame has already
     * missed its slot: its first wait lands it in the next one, and waiting
     * out a second headset frame on top held the title back a whole frame
     * more (at 120 Hz a 17 ms frame cost 25). The compositor shows the last
     * images again by itself. vr_skip_late 0 waits them all. */
    if (frames > 1 && X.skip_late && X.period > 0 && X.last_end > 0 &&
        (now_s() - X.last_end) * 1e9 > (double)X.period) {
        X.late_skips += (unsigned)(frames - 1);
        frames = 1;
    }
    /* Held to the title's rate (vr_title_rate): a title frame ready before
     * it is due waits out headset frames showing the last images again (the
     * compositor turns them with the head); one that is late is shown at
     * once, and the grid starts again from it rather than catching up. At
     * 120 Hz that is two headset frames a title frame, at 90 two and one in
     * turn, at 72 one with an extra one now and then. */
    if (X.even)
        frames = 1;
    for (k = 0; k < frames; k++) {
        XrFrameWaitInfo wi = { XR_TYPE_FRAME_WAIT_INFO };
        XrFrameState fs = { XR_TYPE_FRAME_STATE };
        XrFrameBeginInfo bi = { XR_TYPE_FRAME_BEGIN_INFO };
        VrWheelView wv;

        int ahead = k == 0 && X.ahead_begun;

        if (ahead) {
            /* Waited for and begun as the last frame ended (below). */
            fs = X.ahead_fs;
            X.ahead_begun = 0;
        } else {
            double w0 = now_s();
            if (!xr_ok(wait_frame(&wi, &fs), "xrWaitFrame"))
                return;
            while (k == 0 && X.even && X.title_due > 0 &&
                   fs.predictedDisplayPeriod > 0 && fs.shouldRender &&
                   fs.predictedDisplayTime < X.title_due - fs.predictedDisplayPeriod / 2) {
                /* Early: this headset frame shows the last title frame again. */
                XrFrameBeginInfo hb = { XR_TYPE_FRAME_BEGIN_INFO };
                VrWheelView hv;
                if (!xr_ok(p_xrBeginFrame(X.session, &hb), "xrBeginFrame"))
                    return;
                X.xr_frames++;
                X.held_early++;
                if (X.sw_last)
                    X.sw_early++;       /* judged as a share in report() */
                vr_core_wheel_view(&hv);
                play_haptics();
                vr_core_frame_tick(1.0 / X.refresh);
                /* With the eyes those images were drawn for. X.views are
                 * already the next frame's (located as the last one ended):
                 * given those, the compositor turned the old picture as if
                 * drawn for the new head, and every repeat jumped with the
                 * head's motion -- the smear of the title held to 60. */
                X.again = 1;
                end_frame(fs.predictedDisplayTime, X.last_stereo ? 2 : 0, hv.open);
                X.again = 0;
                X.last_display = fs.predictedDisplayTime;
                wi.type = XR_TYPE_FRAME_WAIT_INFO;
                fs.type = XR_TYPE_FRAME_STATE;
                fs.next = NULL;
                if (!xr_ok(wait_frame(&wi, &fs), "xrWaitFrame"))
                    return;
            }
            X.t_wait += now_s() - w0;
            X.t_wait_k[k ? 1 : 0] += now_s() - w0;
            if (now_s() - w0 > X.t_wait_max)
                X.t_wait_max = now_s() - w0;
        }
        if (k == 0) {
            /* Headset frames at the display's rate (with SpaceWarp the
             * runtime's period is twice it). */
            XrDuration dp = X.refresh > 1.0f ? (XrDuration)(1e9 / X.refresh) : fs.predictedDisplayPeriod;
            if (X.title_shown > 0 && dp > 0) {
                long long d = (long long)((fs.predictedDisplayTime - X.title_shown + dp / 2) / dp);
                X.cad[d < 1 ? 0 : d > 4 ? 4 : (int)d]++;
                rate_shown(d);
            }
            X.title_shown = fs.predictedDisplayTime;
            if (X.even) {
                /* The next title frame's place on the grid: one rate's
                 * interval on, or from this one when it came a headset
                 * frame or more late. */
                XrDuration step = (XrDuration)(1000000000.0 / X.title_rate);
                if (!X.title_due || fs.predictedDisplayTime >= X.title_due + fs.predictedDisplayPeriod)
                    X.title_due = fs.predictedDisplayTime + step;
                else
                    X.title_due += step;
            }
        }
        if (!ahead && !xr_ok(p_xrBeginFrame(X.session, &bi), "xrBeginFrame"))
            return;
        X.xr_frames++;
        if (k == 0 && X.predicted && fs.predictedDisplayPeriod > 0) {
            /* How much later than it was located for the frame is shown,
             * followed slowly and at most three headset frames: the next
             * one is located that much later. */
            double late = (double)(fs.predictedDisplayTime - X.predicted);
            X.late_ema = X.late_ema * 0.9 + late * 0.1;
            if (X.late_ema < 0)
                X.late_ema = 0;
            if (X.late_ema > 3.0 * (double)fs.predictedDisplayPeriod)
                X.late_ema = 3.0 * (double)fs.predictedDisplayPeriod;
            X.late_sum += late;
            X.late_n++;
        }
        X.last_display = fs.predictedDisplayTime;
        X.period = fs.predictedDisplayPeriod;
        vr_core_wheel_view(&wv);
        if (fs.shouldRender) {
            if (k == 0) {
                double a = now_s();
                present_title_frame(stereo, &wv, dumping);
                memcpy(X.shown_views, X.views, sizeof X.views);
                X.t_copy += now_s() - a;
                if (stereo)
                    X.stereo_frames++;
                if (dumping)
                    X.dumps++;
            }
            play_haptics();
            /* The time this frame is shown for: one headset frame, or two
             * with SpaceWarp (the runtime's period). */
            vr_core_frame_tick(fs.predictedDisplayPeriod > 0 ? (double)fs.predictedDisplayPeriod * 1e-9
                                                             : 1.0 / (X.refresh > 1.0f ? X.refresh : 72.0));
            if (X.sw_ready) {
                X.sw_chained++;
                if (X.lens_eyes)
                    X.sw_scoped++;
                X.sw_period_sum += (double)fs.predictedDisplayPeriod;
            }
            /* No HUD layer: the HUD is in the eyes' pictures, on its plane. */
            end_frame(fs.predictedDisplayTime, stereo ? 2 : 0, wv.open);
            if (k == 0)
                ls_frame(fs.predictedDisplayTime, stereo, X.even ? X.title_rate : 0);
        } else {
            if (k == 0)
                ls_frame(0, 0, 0);
            XrFrameEndInfo fe = { XR_TYPE_FRAME_END_INFO };
            fe.displayTime = fs.predictedDisplayTime;
            fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
            p_xrEndFrame(X.session, &fe);
        }
    }
    /* The next title frame's eyes, for when it is expected to be shown. */
    vr_core_eye_frame();
    if (X.ahead_on && xbox_vr_world_paced() && X.running && !X.exiting && !vr_core_menu_open()) {
        /* Its headset frame waited for and begun now, before the title draws
         * it, and its eyes located for the time the runtime gives: the order
         * an OpenXR app keeps. Waited for only after the title had drawn,
         * the runtime counted the title's CPU and then its GPU as one frame
         * (7 + 7 ms) and paced it to 68 frames a second at 120 Hz, where in
         * this order the next frame's drawing overlaps this one's GPU work
         * (the headset's log). */
        XrFrameWaitInfo wi = { XR_TYPE_FRAME_WAIT_INFO };
        XrFrameState fs = { XR_TYPE_FRAME_STATE };
        XrFrameBeginInfo bi = { XR_TYPE_FRAME_BEGIN_INFO };
        double w0 = now_s();
        if (xr_ok(wait_frame(&wi, &fs), "xrWaitFrame")) {
            X.t_wait += now_s() - w0;
            X.t_wait_k[0] += now_s() - w0;
            if (xr_ok(p_xrBeginFrame(X.session, &bi), "xrBeginFrame")) {
                X.ahead_fs = fs;
                X.ahead_begun = 1;
                X.predicted = fs.predictedDisplayTime;
                locate_all(X.predicted);
                X.have_views = X.vv.valid;
                goto views_ready;
            }
        }
    }
    if (X.last_display && X.period) {
        X.predicted = next_display_time();
        locate_all(X.predicted);
        X.have_views = X.vv.valid;
    }
views_ready:
    /* Choose the layer count from the same predicted pose that sets the
     * scope projection. Only drain the render queue when it changes. */
    {
        VrScopeView sv;
        vr_core_scope_view(&sv);
        uint32_t views = sv.on && sv.sight != XBOX_VR_SIGHT_DOT ? 3 : 2;
        if (views != X.views_next) {
            X.views_next = views;
            rhi_vulkan_set_view_limit(views);
        }
    }
}

/* QUIT GAME (the VR menu): the runtime asked to end the session, as the
 * Quest's own menu does, so the app closes the usual way (STOPPING, then
 * EXITING, then the title's frame ends the process, vr_rt_title_frame);
 * ended here if the runtime refuses, or has not answered in 3 s. */
/* ── the frame rate, a level at a time ───────────────────────────────
 *
 * For a test round (scripts/perf_table.py makes a table of it): each
 * level's title frames in stereo with the menu shut, as a histogram of
 * their OpenXR display intervals (0.25 ms buckets, to 100 ms), GPU
 * work, frames later than the current pacing allows (including the
 * longer interval of a non-integer cadence), and the worst second with
 * where the player was then. fps is the frames over the time they took
 * (played), not over the level's time, which counts the menu and the
 * headset put down too. Written as one [PERF]
 * line when the level changes, when the headset is put down or the game
 * quits, and every minute (each line the level so far: the last one
 * counts). vr_level_stats 0 turns it off. */
#define LS_BUCKETS 400                  /* 0.25 ms each */
static struct {
    int      on, started;
    unsigned level;                     /* vr_core_levels' last */
    unsigned levels;                    /* its count, as last seen */
    double   t0, last_line;             /* the level's start; the last line, s */
    double   played;                    /* the frames counted: their time, s */
    char     name[32];                  /* the level's name, as last seen while it was played */
    unsigned native_frames, held_frames, missed_slots;
    double   worst_title_ms;
    unsigned frames, slow;              /* frames counted; those that missed the slot */
    unsigned hist[LS_BUCKETS + 1];      /* the last: 100 ms or more */
    double   worst_ms, gpu_sum;
    float    gpu_max;
    double   hz;
    float    scale;
    char     preset[64];                /* last measured frame, before menu edits or standby */
    /* The second now, and the worst whole one: its frames, when, where. */
    XrTime   previous;                  /* previous fresh stereo frame, excluding repeats */
    double   sec_t0, sec_played;
    unsigned sec_frames;
    unsigned worst_sec;                 /* frames; 0: none whole yet */
    double   worst_sec_at;
    float    worst_pos[3];
    int      worst_pos_set;
} LS;

static double ls_pct(double p)
{
    unsigned want = (unsigned)(p * (double)LS.frames), n = 0;
    int k;

    if (!LS.frames)
        return 0.0;
    for (k = 0; k <= LS_BUCKETS; k++) {
        n += LS.hist[k];
        if (n > want)
            return (k + 0.5) * 0.25;
    }
    return LS_BUCKETS * 0.25;
}

static void ls_line(const char *why)
{
    double secs = now_s() - LS.t0;
    double slot_ms = LS.hz > 0.0 ? 1000.0 / LS.hz : 1000.0 / 72.0;
    char where[64] = "";

    if (!LS.on || !LS.started || !LS.frames)
        return;
    if (LS.worst_pos_set)
        snprintf(where, sizeof where, " pos=(%.1f,%.1f,%.1f)", (double)LS.worst_pos[0],
                 (double)LS.worst_pos[1], (double)LS.worst_pos[2]);
    LOGF("[PERF] level=%u name=\"%s\" why=%s build=\"%s\" preset=\"%s\" hz=%.0f slot_ms=%.2f timing=display secs=%.0f "
         "played=%.1f frames=%u fps=%.1f p50=%.2f p95=%.2f p99=%.2f worst=%.1f gpu_avg=%.2f gpu_max=%.1f "
         "slow=%u worst_sec=%u worst_at=%.0f native=%u held=%u missed_slots=%u title_max_ms=%.2f thermal_cpu=%d thermal_gpu=%d scale=%.2f%s\n",
         LS.level, LS.name, why, recomp_build_name(), LS.preset, LS.hz, slot_ms, secs,
         LS.played, LS.frames, LS.played > 0.0 ? LS.frames / LS.played : 0.0, ls_pct(0.50), ls_pct(0.95),
         ls_pct(0.99), LS.worst_ms, LS.gpu_sum / LS.frames, (double)LS.gpu_max, LS.slow, LS.worst_sec,
         LS.worst_sec_at, LS.native_frames, LS.held_frames, LS.missed_slots, LS.worst_title_ms,
         X.warm_cpu, X.warm_gpu, (double)LS.scale, where);
    LS.last_line = now_s();
}

static void ls_start(unsigned level, unsigned levels)
{
    int on = LS.on;

    memset(&LS, 0, sizeof LS);
    LS.on = on;
    LS.started = 1;
    LS.level = level;
    LS.levels = levels;
    LS.t0 = LS.last_line = LS.sec_t0 = now_s();
}

/* Count new title submissions on the runtime's display timeline. The
 * title's CPU work alone excludes the wait and cannot measure fps. */
static void ls_frame(XrTime displayed, int stereo, int rate)
{
    static int read;
    unsigned last, levels;
    double now = now_s(), dt, ms, slots = 1.0;
    double hz = X.refresh > 1.0f ? X.refresh : 72.0;
    int k;

    if (!read) {
        read = 1;
        LS.on = recomp_config_bool("RECOMP_VR_LEVEL_STATS", "vr_level_stats", 1);
    }
    levels = vr_core_levels(&last);
    if (!LS.started || levels != LS.levels) {
        ls_line("level");
        ls_start(last, levels);
        X.game_fps = 0;
    }
    if (!stereo || vr_core_menu_open())
        displayed = 0;
    dt = LS.previous && displayed > LS.previous ? (displayed - LS.previous) * 1e-9 : 0.0;
    LS.previous = displayed;
    if (dt <= 0.0 || dt > 1.0) {
        if (displayed && LS.on)
            snprintf(LS.preset, sizeof LS.preset, "%s", vr_core_preset_name());
        LS.sec_t0 = now;
        LS.sec_frames = 0;
        LS.sec_played = 0.0;
        return;
    }
    LS.sec_frames++;
    LS.sec_played += dt;
    if (LS.sec_played >= 0.99999) {
        X.game_fps = (float)(LS.sec_frames / LS.sec_played);
        X.game_hz = (float)hz;
        if (LS.on && (!LS.worst_sec || LS.sec_frames < LS.worst_sec)) {
            LS.worst_sec = LS.sec_frames;
            LS.worst_sec_at = LS.sec_t0 - LS.t0;
            LS.worst_pos_set = vr_core_pos(LS.worst_pos);
        }
        LS.sec_t0 = now;
        LS.sec_frames = 0;
        LS.sec_played = 0.0;
    }
    if (!LS.on)
        return;
    ms = dt * 1000.0;
    k = (int)(ms * 4.0);
    LS.hist[k > LS_BUCKETS ? LS_BUCKETS : k]++;
    LS.frames++;
    LS.played += dt;
    LS.hz = hz;
    LS.scale = vr_rt_dynres_scale();
    if (rate > 0)
        slots = ceil(hz / rate - 0.001);
    if (slots > 1.0)
        LS.held_frames++;
    else if (dt * hz >= 0.5 && dt * hz < 1.5)
        LS.native_frames++;
    if (dt * hz >= slots + 0.5) {
        LS.slow++;
        LS.missed_slots += (unsigned)(dt * hz + 0.5 - slots);
    }
    if (1000.0 * X.title_dt > LS.worst_title_ms)
        LS.worst_title_ms = 1000.0 * X.title_dt;
    /* The name while this level is the one played: the next level's is set
     * before its count changes, so it is not read at the line. */
    if (last == LS.level && vr_core_level_name()[0])
        snprintf(LS.name, sizeof LS.name, "%s", vr_core_level_name());
    if (ms > LS.worst_ms)
        LS.worst_ms = ms;
    LS.gpu_sum += X.last_gpu_ms;
    if (X.last_gpu_ms > LS.gpu_max)
        LS.gpu_max = X.last_gpu_ms;
    if (now - LS.last_line >= 60.0)
        ls_line("minute");
}

static void quit_check(void)
{
    if (!vr_core_menu_quit())
        return;
    if (X.quit_at <= 0.0) {
        X.quit_at = now_s();
        ls_line("quit");
        LOGF("[VR] quit game (the VR menu): the session's end asked for\n");
        if (!X.session || XR_FAILED(p_xrRequestExitSession(X.session))) {
            LOGF("[VR] quit game: refused by the runtime; the app ends now\n");
            fflush(NULL);
            _exit(0);
        }
    } else if (now_s() - X.quit_at > 3.0) {
        LOGF("[VR] quit game: the runtime did not end the session; the app ends now\n");
        fflush(NULL);
        _exit(0);
    }
}

/* ── the VR menu over a game that goes on ─────────────────────────────
 *
 * In a network game the title cannot be held: its network code would stop
 * answering, the others would see this player frozen and then dropped, and
 * a host held is everyone's game stopped. So there the menu does not pause
 * (vr_core_menu_live, decided as it opens). The title draws its frames as
 * ever, with the pad at rest (vr_core.c: the controllers drive the menu),
 * and the panel is one more picture of each title frame -- drawn with the
 * eyes' (present_title_frame) and a layer of every headset frame
 * (end_frame), the repeats of a title held to 60 included. The sound plays
 * on. Not seen in a headset when written. */

/* The panel's place: menu_at is the head (or, moved, where the panel's
 * middle is less `dist` towards the head), level, facing the panel. Flat or
 * curved, the panel's middle is `dist` along its -z. */
static void menu_face(VrV3 mid, VrV3 head)
{
    float w, h, dist;
    int curved;
    VrV3 f = v3_sub(mid, head);

    menu_panel(&w, &h, &dist, &curved);
    f.y = 0;
    if (v3_len(f) < 1e-3)
        f = v3(0, 0, -1);
    f = v3_norm(f);
    X.menu_at.p = v3_sub(mid, v3_scale(f, dist));
    X.menu_at.q = facing(X.menu_at.p, v3_sub(X.menu_at.p, f));
}

/* As the menu opens: ahead of where the head looks, level; or, once the
 * grab bar has moved it, where it was left from the head. */
static void menu_place(VrPose head)
{
    VrV3 fwd = q_rotate(head.q, v3(0, 0, -1)), right, mid;

    fwd.y = 0;
    if (v3_len(fwd) < 1e-3)
        fwd = v3(0, 0, -1);
    fwd = v3_norm(fwd);
    if (!X.menu_off_set) {
        X.menu_at.p = head.p;
        X.menu_at.q = facing(head.p, v3_sub(head.p, fwd));
        return;
    }
    right = v3(-fwd.z, 0, fwd.x);
    mid = v3_add(head.p, v3_add(v3_scale(right, X.menu_off.x),
                                 v3_add(v3(0, X.menu_off.y, 0), v3_scale(fwd, X.menu_off.z))));
    menu_face(mid, head.p);
}

/* Each headset frame the menu shows: the grab bar held (vr_core.c), the
 * panel goes with the hand -- the bar stays where its ray met it, as far
 * along the ray, and the panel turns to face the head (level). Let go, its
 * place from the head is kept for the next opening. RECENTRE puts it back
 * ahead. */
static void menu_move(XrTime t)
{
    int hand = vr_core_menu_moving();
    VrPose aim, head;
    VrV3 dir, mid, grab, fwd, right, rel;
    float w, h, dist;
    double below;
    int curved;

    if (vr_core_menu_place_reset() && X.menu_off_set) {
        X.menu_off_set = 0;
        if (locate(X.view, t, &head))
            menu_place(head);
        LOGF("[VR] menu: back ahead (recentred)\n");
    }
    if (hand < 0 || hand > 1) {
        X.move_hand = -1;
        return;
    }
    if (!locate(X.aim_space[hand], t, &aim) || !locate(X.view, t, &head))
        return;
    menu_panel(&w, &h, &dist, &curved);
    below = h * (VR_MENU_HANDLE_Y / VR_MENU_H - 0.5);      /* the bar under the middle, m */
    dir = q_rotate(aim.q, v3(0, 0, -1));
    if (X.move_hand != hand) {
        mid = pose_apply(X.menu_at, v3(0, 0, -dist));
        grab = v3_sub(mid, v3(0, below, 0));
        X.move_d = v3_len(v3_sub(grab, aim.p));
        if (X.move_d < 0.2)
            X.move_d = 0.2;
        X.move_hand = hand;
    }
    grab = v3_add(aim.p, v3_scale(dir, X.move_d));
    mid = v3_add(grab, v3(0, below, 0));
    {
        /* Not nearer the head than 35 cm (level). */
        VrV3 flat = v3_sub(mid, head.p);
        double r;
        flat.y = 0;
        r = v3_len(flat);
        if (r < 0.35) {
            flat = r < 1e-3 ? q_rotate(head.q, v3(0, 0, -1)) : flat;
            flat.y = 0;
            flat = v3_scale(v3_norm(flat), 0.35);
            mid = v3(head.p.x + flat.x, mid.y, head.p.z + flat.z);
        }
    }
    menu_face(mid, head.p);
    fwd = q_rotate(head.q, v3(0, 0, -1));
    fwd.y = 0;
    if (v3_len(fwd) < 1e-3)
        fwd = v3(0, 0, -1);
    fwd = v3_norm(fwd);
    right = v3(-fwd.z, 0, fwd.x);
    rel = v3_sub(mid, head.p);
    X.menu_off = v3(v3_dot(rel, right), rel.y, v3_dot(rel, fwd));
    X.menu_off_set = 1;
}

/* Each title frame, before it is presented: whether the panel is one of its
 * pictures, and where it stands (as menu_pause places it: ahead of where the
 * head looked as it opened, level). */
static void menu_live_begin(void)
{
    /* A frozen level and a live network match share just the panel. The
     * frozen title keeps rendering, with the game clock and sound held. */
    int frozen = xbox_vr_menu_redrawing();
    if (X.menu_audio_held != frozen) {
        X.menu_audio_held = frozen;
        recomp_audio_output_pause(frozen);
        LS.previous = 0;
        G.gpu_total = rhi_vulkan_gpu_ms_total();
        dynres_forget();
    }
    if (!frozen && !vr_core_menu_live()) {
        X.menu_live = 0;
        X.menu_placed = 0;
        return;
    }
    if (!X.menu_placed) {
        VrPose head;
        XrTime t = X.predicted ? X.predicted : X.last_display;
        if (t && locate(X.view, t, &head)) {
            menu_place(head);
            X.menu_placed = 1;
            LOGF("[VR] menu: panel layered over fresh eye views\n");
        }
    }
    X.menu_live = X.menu_placed;
    if (X.menu_live)
        menu_move(X.predicted ? X.predicted : X.last_display);
}

/* After the title frame was shown: the pointer for the next input, the
 * pages' own work, and the menu's screenshot -- what menu_pause does in its
 * loop, once a title frame here. */
static void menu_live_end(void)
{
    if (X.menu_live && X.last_display) {
        VrPose aim[2], at = X.menu_at;
        float w, h, dist;
        int ok[2], k, curved;
        for (k = 0; k < 2; k++)
            ok[k] = locate(X.aim_space[k], X.last_display, &aim[k]);
        menu_panel(&w, &h, &dist, &curved);
        if (!curved)
            at.p = pose_apply(X.menu_at, v3(0, 0, -dist));
        vr_core_menu_aim(&at, w, h, curved ? dist : 0.0f, aim, ok);
    }
    vr_core_menu_tick();                /* the title's work for its pages, on its own thread */
    {
        int shot = vr_core_menu_take_shot();
        if (shot >= 0) {
            char path[64];
            snprintf(path, sizeof path, "vr_shot_%d.bmp", shot);
            if (hle_d3d8_dump_back_buffer(path) == 0)
                LOGF("[VR] menu: the left eye saved as %s\n", path);
            else
                LOGF("[VR] menu: the screenshot could not be saved\n");
        }
    }
}

/* ── the VR menu: the game paused ─────────────────────────────────────
 *
 * While the menu is open (both sticks clicked, vr_core.c) the title is held
 * here, at the end of its frame: nothing of the game runs. Each headset
 * frame shows the last frame's images again, with the eyes they were drawn
 * for (the compositor turns them with the head), the menu's panel in front
 * of where the head looked when it opened, and the controllers drive the
 * menu. The sound device is paused meanwhile. */
static void menu_pause(int stereo)
{
    int placed = 0;

    if (X.ahead_begun) {
        /* The headset frame begun for the next title frame: shown with the
         * last images, so the menu's own frames start from a clean slate. */
        X.ahead_begun = 0;
        X.again = 1;                    /* the last images, with their own eyes */
        end_frame(X.ahead_fs.predictedDisplayTime, stereo ? 2 : 0, 0);
        X.again = 0;
    }
    recomp_audio_output_pause(1);
    while ((vr_core_menu_open() || X.quit_at > 0.0) && X.session && !X.exiting) {
        XrFrameWaitInfo wi = { XR_TYPE_FRAME_WAIT_INFO };
        XrFrameState fs = { XR_TYPE_FRAME_STATE };
        XrFrameBeginInfo bi = { XR_TYPE_FRAME_BEGIN_INFO };

        poll_events();
        quit_check();
        if (!X.running) {
            usleep(16000);
            continue;
        }
        sync_input();
        vr_core_menu_tick();            /* the title's work for its pages, on its own thread */
        {
            /* The menu's "save screenshot": the paused frame's left eye, at
             * its full size, into the app's folder (the working one). */
            int shot = vr_core_menu_take_shot();
            if (shot >= 0) {
                char path[64];
                snprintf(path, sizeof path, "vr_shot_%d.bmp", shot);
                if (hle_d3d8_dump_back_buffer(path) == 0)
                    LOGF("[VR] menu: the left eye saved as %s\n", path);
                else
                    LOGF("[VR] menu: the screenshot could not be saved\n");
            }
        }
        if (!vr_core_menu_open())
            break;
        if (!xr_ok(p_xrWaitFrame(X.session, &wi, &fs), "xrWaitFrame") ||
            !xr_ok(p_xrBeginFrame(X.session, &bi), "xrBeginFrame"))
            break;
        if (!placed) {
            /* Where the head is, level, facing where it looks: the panel
             * is put ahead of that (end_frame, menu_panel). */
            VrPose head;
            if (locate(X.view, fs.predictedDisplayTime, &head)) {
                menu_place(head);
                placed = 1;
            }
        }
        if (placed)
            menu_move(fs.predictedDisplayTime);
        if (fs.shouldRender && placed) {
            VrMenuView mv;
            uint32_t idx;
            RhiView *dst = chain_acquire(&X.chain[SC_MENU], &idx);

            vr_core_menu_view(&mv);
            if (dst) {
                XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
                vr_draw_menu(dst, X.chain[SC_MENU].w, X.chain[SC_MENU].h, &mv);
                rhi_vulkan_external_ready(X.chain[SC_MENU].img[idx]);
                rhi_vulkan_flush_frame();
                p_xrReleaseSwapchainImage(X.chain[SC_MENU].sc, &ri);
                X.chain[SC_MENU].drawn = 1;
            }
            play_haptics();
            X.menu_frame = 1;
            end_frame(fs.predictedDisplayTime, stereo ? 2 : 0, 0);
            X.menu_frame = 0;
            {
                /* The pointer: where the hands aim at the panel just
                 * shown, for the next input (vr_core.c, menu_ptr_update). */
                VrPose aim[2], at = X.menu_at;
                float w, h, dist;
                int ok[2], k, curved;
                for (k = 0; k < 2; k++)
                    ok[k] = locate(X.aim_space[k], fs.predictedDisplayTime, &aim[k]);
                menu_panel(&w, &h, &dist, &curved);
                if (!curved)
                    at.p = pose_apply(X.menu_at, v3(0, 0, -dist));
                vr_core_menu_aim(&at, w, h, curved ? dist : 0.0f, aim, ok);
            }
        } else {
            XrFrameEndInfo fe = { XR_TYPE_FRAME_END_INFO };
            fe.displayTime = fs.predictedDisplayTime;
            fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
            p_xrEndFrame(X.session, &fe);
        }
    }
    recomp_audio_output_pause(0);
}

/* ── the frame ────────────────────────────────────────────────────────── */

void vr_rt_title_frame(int frame_whole)
{
    int k, frames, stereo;
    double per;

    if (!X.session || X.exiting) {
        if (X.exiting) {
            LOGF("[VR] the headset closed the app\n");
            /* Ended here without the libraries' exit-time destructors: run
             * by exit() under the game's own threads and the sound device's
             * callback thread, both still going, they destroyed mutexes
             * those threads then locked, and every exit aborted (FORTIFY,
             * three in one session; then a fault in the crash handler as
             * the OpenXR loader went). Nothing kept needs them: the log is
             * flushed here, and the game's saves are written as it writes
             * them, and the VR menu's choices as the focus went (or here).
             * The exit handlers are diagnostics not used on the headset. */
            vr_core_menu_keep();
            fflush(NULL);
            _exit(0);
        }
        return;
    }
    poll_events();
    quit_check();
    if (!X.running) {
        /* Nothing paces the title while the headset is off. The level so
         * far is written once, in case the game is not taken up again. */
        if (LS.started && LS.last_line < X.last_end)
            ls_line("paused");
        LS.previous = 0;
        usleep(16000);
        return;
    }
    if (X.last_end > 0) {
        double dt = now_s() - X.last_end;
        X.t_title += dt;
        if (dt > X.t_title_max)
            X.t_title_max = dt;
        X.title_dt = dt;
    } else {
        X.title_dt = 0;
    }
    sync_input();
    menu_live_begin();
    X.title_frames++;
    report();

    if (xbox_vr_single_pass()) {
        /* The headset frames a title frame is shown for, as below -- but
         * one, always, for a title that keeps its world's pace itself
         * (xbox_vr_set_world_paced): it draws as fast as it can, each frame
         * with the head as it is then. Counted as for a title held to 60,
         * a frame that came quickly (one drawn without a step) was shown
         * for two headset frames at 120 Hz, waiting out the second, and the
         * frames came one and two headset frames apart: the head's motion
         * juddered (the headset's video). */
        per = X.refresh > 1.0f ? X.refresh / 60.0 : 1.0;
        X.due += per;
        frames = (int)X.due;
        if (frames < 1)
            frames = 1;
        if (frames > 3)
            frames = 3;
        X.due -= frames;
        if (X.due < 0)
            X.due = 0;
        if (xbox_vr_world_paced() || xbox_vr_menu_redrawing()) {
            frames = 1;
            X.due = 0;
        }
        {
            double in = now_s(), waited = X.t_wait;
            single_pass_frame(frames);
            if (!xbox_vr_menu_redrawing())
                rate_frame(X.title_dt, (now_s() - in) - (X.t_wait - waited));
        }
        if (vr_core_menu_live() || xbox_vr_menu_redrawing()) {
            menu_live_end();
        } else if (vr_core_menu_open()) {
            LS.previous = 0;
            menu_pause(X.last_stereo);
            /* The menu's own frames are not a title frame's work (rate_frame). */
            G.gpu_total = rhi_vulkan_gpu_ms_total();
            dynres_forget();
            /* The eyes for the next title frame, located after the pause. */
            if (X.last_display && X.period) {
                X.predicted = next_display_time();
                locate_all(X.predicted);
                X.have_views = X.vv.valid;
            }
        }
        direct_next();                  /* where the next title frame is drawn */
        hud_layer_next();               /* and its HUD */
        dynres_frame();                 /* and at what size */
        governor_frame();               /* and with which lights, if the GPU cannot hold them */
        clocks_frame();                 /* and at what clocks (Auto) */
        X.last_end = now_s();
        return;
    }
    stereo = xbox_vr_mode() == XBOX_VR_MODE_STEREO && frame_whole;
    if (stereo != X.last_stereo) {
        LOGF("[VR] %s\n", stereo ? "stereo" : "virtual screen");
        X.last_stereo = stereo;
    }
    /* The title runs at 60: show as many headset frames as fit its period. */
    per = X.refresh > 1.0f ? X.refresh / 60.0 : 1.0;
    X.due += per;
    frames = (int)X.due;
    if (frames < 1)
        frames = 1;
    if (frames > 3)
        frames = 3;
    X.due -= frames;
    if (X.due < 0)
        X.due = 0;

    for (k = 0; k < frames; k++) {
        XrFrameWaitInfo wi = { XR_TYPE_FRAME_WAIT_INFO };
        XrFrameState fs = { XR_TYPE_FRAME_STATE };
        XrFrameBeginInfo bi = { XR_TYPE_FRAME_BEGIN_INFO };
        VrWheelView wv;
        int draw = k == 0 || X.rerender;

        {
            double w0 = now_s();
            if (!xr_ok(wait_frame(&wi, &fs), "xrWaitFrame"))
                return;
            X.t_wait += now_s() - w0;
        }
        if (!xr_ok(p_xrBeginFrame(X.session, &bi), "xrBeginFrame"))
            return;
        X.xr_frames++;
        if (fs.shouldRender) {
            /* A shown-again frame keeps the poses it was drawn with; the
             * compositor turns it to the head's newest. */
            if (draw)
                locate_all(fs.predictedDisplayTime);
            vr_core_wheel_view(&wv);
            if (draw) {
                if (stereo)
                    draw_eyes();
                else
                    draw_screen();
                if (wv.open)
                    draw_wheel(&wv);
                rhi_vulkan_flush();
            }
            play_haptics();
            vr_core_frame_tick(1.0 / (X.refresh > 1.0f ? X.refresh : 72.0));
            end_frame(fs.predictedDisplayTime, stereo, wv.open);
            if (k == 0)
                ls_frame(fs.predictedDisplayTime, stereo, 60);
        } else {
            if (k == 0)
                ls_frame(0, 0, 0);
            XrFrameEndInfo fe = { XR_TYPE_FRAME_END_INFO };
            fe.displayTime = fs.predictedDisplayTime;
            fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
            p_xrEndFrame(X.session, &fe);
        }
    }
    /* In stereo the frame as the title drew it is never shown: its draws
     * are kept, not drawn (the eyes draw them again). */
    xbox_D3D8VrSetPass(stereo ? XBOX_D3D8_VR_PASS_SKIP : XBOX_D3D8_VR_PASS_NONE);
    X.last_end = now_s();
}

#endif /* __ANDROID__ */
