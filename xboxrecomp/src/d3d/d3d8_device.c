/**
 * D3D8 Compatibility Device Implementation
 *
 * Implements the Xbox D3D8 IDirect3DDevice8 interface on the host GPU
 * through rhi.h. The game's translated code calls D3D8 methods through COM
 * vtables; this layer keeps the D3D8 state, owns the scene target, the
 * device depth buffer and the UP rings, and draws through whichever rhi.h
 * backend is in use (D3D11 on Windows; Vulkan is the portable one).
 *
 * Architecture:
 * - The backend creates the device and swap chain (rhi_device_create)
 * - Render state tracking: D3D8 states mapped to rhi.h state objects
 * - Texture/buffer management: D3D8 resource handles wrap rhi.h objects
 * - Fixed-function pipeline: emulated with generated HLSL shaders (the
 *   Xbox D3D8 pipeline is configurable but not fully programmable)
 */

#include "d3d8_internal.h"
#include "d3d8_display.h"
#include "d3d8_fvf.h"         /* d3d8_fvf_transformed: draw_extent */
#include "recomp_config.h"   /* RECOMP_VRR */
#include <stdio.h>
#include <string.h>
#include <time.h>            /* RECOMP_VR_DIAG's wall-clock stamps */
/* malloc: without <stdlib.h> its pointer is truncated to int. */
#include <stdlib.h>

/* ================================================================
 * Internal device state
 * ================================================================ */

/* Maximum tracked render states, texture stages, and transforms */
#define MAX_RENDER_STATES    256
#define MAX_TEXTURE_STAGES   4
#define MAX_TSS_STATES       32
#define MAX_TRANSFORMS       512
#define MAX_LIGHTS           8

typedef struct D3D8DeviceState {

    /* The device's own depth buffer and a view of it */
    RhiImage               *depth_image;
    RhiView                *depth_view;

    /* Window */
    HWND                    hwnd;
    /* The size the scene is rendered at. Everything downstream -- the
     * device depth buffer, the default viewport, what clip space maps
     * onto -- follows these, so raising them is the whole of
     * supersampling. */
    UINT                    width;
    UINT                    height;
    /* Dynamic resolution (xbox_D3D8SetSceneActive): frames are drawn into
     * the scene's top-left act_w x act_h, 0 for the whole. Viewports,
     * scissors, clears, screen copies and the lights follow it; the images
     * keep their size. */
    UINT                    act_w;
    UINT                    act_h;
    /* The swap chain's own size, which is what the guest asked to present
     * at. Equal to width/height while nothing is scaled, and then the
     * scene target is the back buffer itself and no resolve runs. */
    UINT                    present_width;
    UINT                    present_height;
    /* The swap chain's real size, which follows the window. Separate from
     * present_width/height because that is the guest's presentation size
     * and must not move when someone drags a corner: the scene is still
     * rendered for a 640x480 guest, and only where it lands changes. */
    UINT                    swap_width;
    UINT                    swap_height;
    RhiImage                 *rhi_scene_image;  /* what every draw goes to */
    RhiView                  *rhi_scene_srv;    /* the finished frame, to read */
    RhiView                  *rhi_default_rtv;  /* "the back buffer" to a title */
    D3DFORMAT               backbuffer_format;

    /* State tracking */
    DWORD                   render_states[MAX_RENDER_STATES];
    DWORD                   tss[MAX_TEXTURE_STAGES][MAX_TSS_STATES];
    D3DMATRIX               transforms[MAX_TRANSFORMS];
    D3DVIEWPORT8            viewport;
    D3DMATERIAL8            material;
    D3DLIGHT8               lights[MAX_LIGHTS];
    BOOL                    light_enable[MAX_LIGHTS];

    /* Current shader/FVF */
    DWORD                   vertex_shader;
    DWORD                   pixel_shader;

    /* Scene state */
    BOOL                    in_scene;

    /* Reference count */
    LONG                    ref_count;
} D3D8DeviceState;

/* Global device instance (Xbox has a single D3D device) */
static D3D8DeviceState g_device_state;
static IDirect3DDevice8 g_device;
static BOOL g_device_initialized = FALSE;

/* Current resource bindings */
static IDirect3DVertexBuffer8 *g_cur_vb = NULL;
static UINT                    g_cur_vb_stride = 0;
static IDirect3DIndexBuffer8  *g_cur_ib = NULL;
static UINT                    g_cur_ib_base_vertex = 0;
static IDirect3DBaseTexture8  *g_cur_textures[4] = { NULL };

/* Bound offscreen render target / depth stencil (NULL = default) */
static D3D8Surface *g_cur_rt = NULL;
/* xbox_D3D8SetScreenInset: the title draws a view into part of the screen
 * to copy it out; a count, so the calls may nest. */
static int g_screen_inset;

/* VR: a draw that goes to the eyes -- to the screen, and not part of a
 * picture the title draws into a corner of it to copy out (the screen's
 * inset, which is kept as drawn, as an offscreen target's draws are). */
int d3d8_screen_inset_on(void)
{
    return g_screen_inset > 0;
}

static int vr_eyes_on_screen(void)
{
    return !g_cur_rt && !g_screen_inset;
}

/* ---- the device thread (src/hle: RECOMP_D3D8_DEVICE_THREAD) ----
 *
 * With it on, the calls src/hle makes into this layer run on a thread of
 * their own, in the order they were made (hle_d3d8_record.c). A title's own
 * call that changes how later draws are made keeps that order too:
 * xbox_D3D8DeviceRun runs it in turn with the draws. One that answers the
 * title, or reads what the draws before it left, first waits for the thread
 * to have run all it was given (xbox_D3D8DeviceSync). Without the thread,
 * both run the call at once, as before. */
static void (*g_dev_sync)(const char *why);
static int  (*g_dev_queue)(void (*fn)(const void *arg), const void *arg, size_t size);

void xbox_D3D8SetDeviceThread(void (*sync)(const char *why),
                              int (*queue)(void (*fn)(const void *arg), const void *arg,
                                           size_t size))
{
    g_dev_sync = sync;
    g_dev_queue = queue;
}

void xbox_D3D8DeviceSync(const char *why)
{
    if (g_dev_sync)
        g_dev_sync(why);
}

void xbox_D3D8DeviceRun(void (*fn)(const void *arg), const void *arg, size_t size)
{
    if (!g_dev_queue || !g_dev_queue(fn, arg, size))
        fn(arg);
}

int xbox_D3D8DeviceSide(void)
{
    return !g_dev_queue || !g_dev_queue(NULL, NULL, 0);
}

int xbox_D3D8DeviceThreadOn(void)
{
    return g_dev_queue != NULL;
}

static void screen_inset_run(const void *arg)
{
    static int said;
    int on = *(const int *)arg;

    /* Lights late: not on the view it copies out. Left queued now: drawn
     * later, they come after the copy all the same, and drawn here they
     * landed before the gun and split the eyes' pass (d3d8_screencopy.c,
     * copy_to_texture). An inset that clears still draws them at its clear.
     * RECOMP_D3D8_LIGHTS_AT_COPY=1: drawn here again. */
    if (on) {
        static int old = -1;
        if (old < 0) {
            const char *v = getenv("RECOMP_D3D8_LIGHTS_AT_COPY");
            old = v && *v == '1';
        }
        if (old)
            d3d8_lights_flush("the screen's inset");
    }
    g_screen_inset += on ? 1 : -1;
    if (g_screen_inset < 0)
        g_screen_inset = 0;
    if (on && !said++)
        fprintf(stderr, "[VR] the title draws a view into a corner of its screen to copy it out: "
                "kept as drawn, not given the eyes\n");
}

void xbox_D3D8SetScreenInset(int on)
{
    xbox_D3D8DeviceRun(screen_inset_run, &on, sizeof on);   /* in turn with the draws */
}

/* A target the screen's width and nearly its height: the title's own
 * picture of the frame, drawn to the screen afterwards. 90% of the height,
 * because a title may render its scene a few lines short and scale it --
 * Pro Evolution Soccer 5 draws a match into 640x448 for a 640x480 screen. */
static BOOL scene_sized(UINT w, UINT h)
{
    UINT gw = d3d8_GetGuestWidth(), gh = d3d8_GetGuestHeight();

    return gw && gh && w >= gw && (unsigned long long)h * 10u >= (unsigned long long)gh * 9u;
}

/* Whether draws go to the screen rather than a texture the title renders
 * into: the device's own back buffer, or a scene-sized target (above),
 * which is what reaches the screen. Hor+ and the camera zoom go by this. A
 * title that renders its match into a texture and composites it was left
 * with an unwidened picture in a squeezed 4:3 box; a shadow map or a
 * reflection is smaller than the screen and still is not widened. */
BOOL d3d8_target_is_screen(void)
{
    return g_cur_rt == NULL || scene_sized(g_cur_rt->width, g_cur_rt->height);
}
static D3D8Surface *g_cur_ds = NULL;
/* The device's own depth buffer as a surface object, so SetRenderTarget can
 * name it: a NULL depth surface means no depth, as in D3D8. */
static D3D8Surface *g_auto_ds = NULL;

/* Palettized texture palettes (256 ARGB entries per stage) */
#define D3D8_PALETTE_ENTRIES 256
static DWORD g_palettes[D3D8_MAX_PALETTES][D3D8_PALETTE_ENTRIES];
static BOOL  g_palettes_initialized = FALSE;

static void d3d8_palettes_init(void)
{
    int p, i;
    if (g_palettes_initialized) return;
    for (p = 0; p < D3D8_MAX_PALETTES; p++)
        for (i = 0; i < D3D8_PALETTE_ENTRIES; i++)
            g_palettes[p][i] = 0xFF000000u | ((DWORD)i * 0x010101u); /* gray ramp */
    g_palettes_initialized = TRUE;
}

void d3d8_SetPalette(DWORD stage, const DWORD *entries)
{
    d3d8_palettes_init();
    if (stage >= D3D8_MAX_PALETTES) return;
    if (entries)
        memcpy(g_palettes[stage], entries, sizeof(g_palettes[stage]));
    else {
        for (int i = 0; i < D3D8_PALETTE_ENTRIES; i++)
            g_palettes[stage][i] = 0xFF000000u | ((DWORD)i * 0x010101u);
    }
}

const DWORD *d3d8_GetPalette(DWORD stage)
{
    d3d8_palettes_init();
    return (stage < D3D8_MAX_PALETTES) ? g_palettes[stage] : g_palettes[0];
}

/* Forward declarations */
static const IDirect3DDevice8Vtbl g_device_vtbl;
static void up_ring_shutdown(void);
static void present_resolve(void);
static void interp_target_destroy(void);
#include "d3d8_overlay.h"
#include "d3d8_touch.h"
#include "d3d8_movie.h"

/* ================================================================
 * Public frame pump (called from recompiled game code)
 * ================================================================ */
void d3d8_PresentFrame(void)
{
    /* Pump Windows messages */
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) ExitProcess(0);
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    /* Present the backbuffer (VSync = 1) */
    if (rhi_device_ready()) {
        present_resolve();
        rhi_present(1);
    }
}

/* ================================================================
 * Internal accessors (used by d3d8_resources/shaders/states)
 * ================================================================ */

IDirect3DDevice8    *d3d8_GetDevice(void) { return &g_device; }

/* The part of the scene drawn into now (xbox_D3D8SetSceneActive). */
static UINT act_w(void)
{
    UINT w = g_device_state.act_w;
    return w && w < g_device_state.width ? w : g_device_state.width;
}

static UINT act_h(void)
{
    UINT h = g_device_state.act_h;
    return h && h < g_device_state.height ? h : g_device_state.height;
}

/* "The back buffer" to a screen copy or a movie: the part drawn into. */
UINT d3d8_GetBackBufferWidth(void)  { return act_w(); }
UINT d3d8_GetBackBufferHeight(void) { return act_h(); }
HWND                 d3d8_GetHWND(void) { return g_device_state.hwnd; }
UINT                 d3d8_GetBackbufferWidth(void) { return act_w(); }
UINT                 d3d8_GetBackbufferHeight(void) { return act_h(); }

/* The size the guest believes it presents at, which is what its
 * pre-transformed (XYZRHW) vertices are measured in. The same as the back
 * buffer until a host renders larger than the guest asked; then every
 * screen-space quad must still be divided by the guest's 640x480, or a
 * scaled-up window draws its menus in the top-left quarter. Set by the HLE
 * from the title's own present parameters; unset means the back buffer. */
static UINT g_guest_width, g_guest_height;
void xbox_D3D8SetGuestSize(UINT width, UINT height)
{
    g_guest_width = width;
    g_guest_height = height;
}
/* Falls back to the presentation size rather than the scene size: those
 * were the same thing before the host could render larger, and a caller
 * that never set a guest size wants the smaller of the two -- dividing a
 * screen-space quad by the scene size would shrink it. */
UINT d3d8_GetGuestWidth(void)  { return g_guest_width  ? g_guest_width  : g_device_state.present_width; }

/* The bound target's size in the guest's pixels: an offscreen target's own
 * (created at the size the title asked for), else the guest's back buffer.
 * What pre-transformed vertices are measured against. */
void d3d8_GetTargetGuestSize(UINT *w, UINT *h)
{
    if (g_cur_rt && g_cur_rt->width && g_cur_rt->height) {
        *w = g_cur_rt->width;
        *h = g_cur_rt->height;
    } else {
        *w = d3d8_GetGuestWidth();
        *h = d3d8_GetGuestHeight();
    }
}

RhiImage *d3d8_GetSceneImage(void)      { return g_device_state.rhi_scene_image; }
RhiView  *d3d8_GetSceneView(void)       { return g_device_state.rhi_scene_srv; }
RhiView  *d3d8_GetDefaultTargetView(void) { return g_device_state.rhi_default_rtv; }

/* The device's depth as a shader input (d3d8_depthcopy.c), NULL where the
 * backend could not make it sampleable. Remade if the image is. */
RhiView *d3d8_GetDepthSampledView(void)
{
    static RhiView  *view;
    static RhiImage *of;
    RhiViewDesc vd;

    if (!g_device_state.depth_image)
        return NULL;
    if (view && of == g_device_state.depth_image)
        return view;
    if (view)
        rhi_view_destroy(view);
    of = g_device_state.depth_image;
    memset(&vd, 0, sizeof vd);
    vd.format = RHI_FORMAT_D24_UNORM_S8_UINT;
    vd.dim = RHI_VIEW_DIM_2D;
    vd.mip_count = 1;
    vd.layer_count = 1;
    view = rhi_view_create(of, RHI_VIEW_SAMPLED, &vd);
    return view;
}

RhiImage *d3d8_GetDepthImage(void) { return g_device_state.depth_image; }

/* What the device's depth holds, for d3d8_depthcopy.c. The host always keeps
 * Z, but a draw made with D3DZB_USEW writes W on the Xbox -- eye distance as
 * a fraction of the projection's far W, linear where Z is hyperbolic -- and a
 * title that reads its depth as colour reads that. Rainbow Six 3 draws its
 * world W-buffered and weights a distance haze by the result: read as Z,
 * everything a few metres off was at the far plane and the haze covered the
 * picture. The projection of the last W-buffered draw that wrote the device's
 * depth is kept, so the copy can turn Z back into W, until a full clear of
 * that depth forgets it. */
static struct { int valid; float m33, m34, m43, m44; } g_wbuffer;

static D3D8Surface *g_auto_ds;
static D3D8Surface *g_cur_ds;

void d3d8_NoteDepthWrite(const DWORD *rs)
{
    const D3DMATRIX *p;

    if (!rs || rs[D3DRS_ZENABLE] != 2u /* D3DZB_USEW */ || !rs[D3DRS_ZWRITEENABLE] ||
        !g_cur_ds || g_cur_ds != g_auto_ds)
        return;
    /* A program's W-buffered draw writes W itself (d3d8_vsh_wbuffer_on), so
     * there is no Z to turn back into W: the copy takes the depth as it is. */
    if (d3d8_shaders_draw_is_program() && d3d8_vsh_wbuffer_on()) {
        g_wbuffer.valid = 0;
        return;
    }
    p = &g_device_state.transforms[D3DTS_PROJECTION];
    g_wbuffer.valid = 1;
    g_wbuffer.m33 = p->_33;
    g_wbuffer.m34 = p->_34;
    g_wbuffer.m43 = p->_43;
    g_wbuffer.m44 = p->_44;
}

int d3d8_GetWBufferProjection(float out[4])
{
    if (!g_wbuffer.valid)
        return 0;
    out[0] = g_wbuffer.m33;
    out[1] = g_wbuffer.m34;
    out[2] = g_wbuffer.m43;
    out[3] = g_wbuffer.m44;
    return 1;
}

/* Guest render-target pixels to host pixels, for the viewport and the
 * scissor rectangle -- the two pieces of state a title hands us measured
 * in pixels rather than normalised.
 *
 * Only the scene target is scaled today. A title's own offscreen target is
 * still created at the size it asked for, so anything bound there keeps a
 * factor of one; that is what lets render-target scaling be a later step
 * rather than a precondition. */
static float rt_scale_x(void)
{
    if (g_cur_rt || !g_device_state.present_width)
        return 1.0f;
    return (float)act_w() / (float)g_device_state.present_width;
}

static float rt_scale_y(void)
{
    if (g_cur_rt || !g_device_state.present_height)
        return 1.0f;
    return (float)act_h() / (float)g_device_state.present_height;
}

/* xbox_D3D8KeepPresented: the frame as it reaches the swap chain. */
static BOOL     g_keep_presented;
static uint8_t *g_presented;
static UINT     g_presented_w, g_presented_h;

void xbox_D3D8KeepPresented(BOOL on) { g_keep_presented = on; }

const uint8_t *xbox_D3D8Presented(UINT *width, UINT *height)
{
    if (width) *width = g_presented_w;
    if (height) *height = g_presented_h;
    return g_presented;
}

static void keep_presented(void)
{
    uint32_t w = 0, h = 0;
    uint8_t *buf;

    if (!g_keep_presented || rhi_swapchain_readback(NULL, 0, &w, &h) != 0 || !w || !h)
        return;
    buf = (uint8_t *)realloc(g_presented, (size_t)w * h * 4u);
    if (!buf)
        return;
    g_presented = buf;
    if (rhi_swapchain_readback(g_presented, w * 4u, &w, &h) == 0) {
        g_presented_w = w;
        g_presented_h = h;
    }
}

static void present_scene(void);
BOOL xbox_D3D8VrSkipDraw(void);
#include "vr/vr_engine.h"
#include "xbox_vr.h"                /* the title's gun tags */
void vr_draw_menu_preview(void);    /* src/d3d/vr_draw.c */
#include "d3d8_vr_eyes.h"
static int g_vr_pass;               /* XBOX_D3D8_VR_PASS_*: see the VR section */
/* Single pass (the VR section): the scene's layers, 2 while the title's own
 * frame draws both eyes, else 0; the eyes' matrices go to vertex b4. */
static int g_vr_layers;
static RhiView *g_vr_layer_srv[D3D8_VR_VIEWS];   /* a view of each layer: the eyes, the scope */
static RhiBuffer *g_vr_eye_cb;
static void vr_layers_destroy(void);
/* A draw, in the eyes or on the HUD's own layer (the VR section). */
static void vr_draw_now(int indexed, uint32_t n, uint32_t first, int32_t base);
/* RECOMP_VR_DIAG (research): see the VR section. */
static void vr_diag_draw(const void *vertices, UINT stride, UINT count, BOOL skipped);
static void vr_diag_frame(void);
static int  g_vrdiag_full;          /* this frame is logged in full */
/* The screen-space draw in hand reaches absurdly far off the screen: see
 * xbox_D3D8VrSkipDraw. */
static BOOL g_vr_2d_wild;
/* ... and the middle of its depths (VR_EYES_WORLD_2D's muzzle test). */
static float g_vr_2d_zmid;
/* ... and its depths lie where the world's do (VR_EYES_WORLD_2D). */
static BOOL g_vr_2d_depth_ok;
/* ... how many of its vertices were read, how many of them at the world's
 * depths, and their least and most depth (the log of a depth-tested one
 * left flat, vr_note_flat_world_2d). */
static UINT  g_vr_2d_n, g_vr_2d_n_world;
static float g_vr_2d_zlo, g_vr_2d_zhi;
/* ... and it covers the whole screen (a fade, a flash, a full-screen pass). */
static BOOL g_vr_2d_full;
/* ... whether its extent was read at all (g_vr_2d_full and the middle mean
 * something). */
static BOOL g_vr_2d_known;
/* ... and its middle, in the title's screen across -1..1 (y up). */
static float g_vr_2d_mid[2];
/* ... and its extent there (x0 y0 x1 y1) and its least and most depth, at
 * the world's depths where it has any: the muzzle test's box. */
static float g_vr_2d_box[4], g_vr_2d_zbox[2];
static BOOL vr_2d_wild(const void *vertices, UINT stride, UINT count);
static BOOL vr_diag_positions(const void *vertices, UINT stride, UINT count,
                              float lo[4], float hi[4], int *comps);
/* A glow draw's own middle, from its vertices (its input positions, the
 * title's screen pixels), for xbox_vr_glow_find. */
static BOOL g_vr_glow_c_ok;
static float g_vr_glow_c[2];
static BOOL draw_reads_full_screen_copy(void);
/* A heat haze in VR (d3d8_vr_eyes.h): the stages reading a whole-screen
 * copy that has its two-eye image, with that bound in their place until
 * the draw is done (vr_haze_end); 0 when the draw is no haze. */
static DWORD g_vr_haze_stages;
static DWORD vr_haze_stages(float extent[2]);
static void vr_haze_end(void);

/* A view of both layers of the scene or its depth, or NULL (the whole
 * image, as without VR) when the scene is not layered. */
static const RhiViewDesc *vr_layers_desc(RhiFormat format)
{
    static RhiViewDesc d[2];
    RhiViewDesc *v = &d[format == RHI_FORMAT_D24_UNORM_S8_UINT];

    if (!g_vr_layers)
        return NULL;
    memset(v, 0, sizeof *v);
    v->format = format;
    v->dim = RHI_VIEW_DIM_2D_ARRAY;
    v->mip_count = 1;
    v->base_layer = 0;
    v->layer_count = (uint32_t)g_vr_layers;
    return v;
}

/* One layer of the layered scene as a plain 2D view, or NULL as above. */
static const RhiViewDesc *vr_layer_desc(RhiFormat format, int layer)
{
    static RhiViewDesc d;

    if (!g_vr_layers)
        return NULL;
    memset(&d, 0, sizeof d);
    d.format = format;
    d.dim = RHI_VIEW_DIM_2D;
    d.mip_count = 1;
    d.base_layer = (uint32_t)layer;
    d.layer_count = 1;
    return &d;
}

/* Where the renderer's own lights are drawn (d3d8_lights.c): the screen's
 * target (both layers in a headset's single pass), the device's depth as a
 * shader input (an array view on Vulkan, one layer or both, which its
 * shader reads by eye), its size, and its layers (0 without a headset).
 * Only while the title draws to the screen with the device's own depth. */
int d3d8_lights_target(RhiView **rtv, RhiView **depth, unsigned *w, unsigned *h, int *layers, int queued)
{
    static RhiView  *view;
    static RhiImage *of;
    RhiImageDesc dd;

    /* Asked for while the title draws its scene with its own depth (not
     * into a corner of the screen); a pass queued then is drawn onto the
     * same whatever is bound by the time it is drawn. */
    if ((!queued && (g_cur_rt || g_screen_inset || !g_cur_ds || g_cur_ds != g_auto_ds)) ||
        !g_device_state.depth_image || !g_device_state.rhi_default_rtv)
        return 0;
    if (strcmp(rhi_backend_name(), "vulkan") != 0) {
        view = NULL;
        of = NULL;
    } else if (!view || of != g_device_state.depth_image) {
        RhiViewDesc vd;
        if (view)
            rhi_view_destroy(view);
        of = g_device_state.depth_image;
        memset(&vd, 0, sizeof vd);
        vd.format = RHI_FORMAT_D24_UNORM_S8_UINT;
        vd.dim = RHI_VIEW_DIM_2D_ARRAY;
        vd.mip_count = 1;
        vd.layer_count = g_vr_layers ? (uint32_t)g_vr_layers : 1u;
        view = rhi_view_create(of, RHI_VIEW_SAMPLED, &vd);
    }
    *depth = view ? view : (of ? NULL : d3d8_GetDepthSampledView());
    if (!*depth)
        return 0;
    rhi_image_get_desc(g_device_state.depth_image, &dd);
    *rtv = g_device_state.rhi_default_rtv;
    /* The part drawn into (dynamic resolution), from the top-left: the
     * depth is read at the same pixels. */
    *w = dd.width < act_w() ? dd.width : act_w();
    *h = dd.height < act_h() ? dd.height : act_h();
    *layers = g_vr_layers;
    return 1;
}

/* Every way a frame reaches the screen comes through here: put the scene
 * on it, at the shape d3d8_display_wide_now gives for this frame, then
 * note the frame done. */
static void follow_vrr(void);

static void two_d_tag_frame(void);

/* Lights late's research trace (late_trace): frames presented, the one
 * traced, its lines left. */
static unsigned long g_late_frames, g_late_traced = (unsigned long)-1;
static int g_late_trace_n;

/* RECOMP_D3D8_SCENE_SCALE (research, a flat screen): the scene drawn at
 * that share of each side (0.5-1), or "sweep": 1, 0.9, 0.8, 0.75 in turn,
 * 60 frames each. After a frame is shown, so the next is drawn at it. A
 * headset's own (vr_dynres, src/vr) decides there instead. */
static void pc_scene_scale(void)
{
    static int mode = -1;
    static float fixed;
    static unsigned long frames;
    static const float sweep[4] = { 1.0f, 0.9f, 0.8f, 0.75f };
    float k;

    if (mode < 0) {
        const char *v = getenv("RECOMP_D3D8_SCENE_SCALE");
        mode = 0;
        if (v && !strcmp(v, "sweep"))
            mode = 2;
        else if (v && *v && (fixed = (float)atof(v)) >= 0.5f && fixed < 1.0f)
            mode = 1;
        if (mode)
            fprintf(stderr, "[D3D8] scene scale (RECOMP_D3D8_SCENE_SCALE, research): %s\n",
                    mode == 2 ? "sweep 1, 0.9, 0.8, 0.75, 60 frames each" : v);
    }
    if (!mode || g_vr_layers || xbox_vr_enabled())
        return;
    k = mode == 1 ? fixed : sweep[(frames++ / 60) % 4];
    xbox_D3D8SetSceneActive((UINT)(g_device_state.width * k) & ~15u, (UINT)(g_device_state.height * k) & ~15u);
}

/* The laser sight's beams into the scene's own pass at the present
 * (xbox_vr_scene_laser), while it is still open: only when the title draws
 * to the screen with the device's own depth, the scene's two (or three)
 * layers, as every draw of its frame went. Otherwise none, and the beams
 * are drawn onto the headset's images afterwards. Before a light pass
 * still waiting: that one is drawn with no depth bound, which ends the
 * pass. */
static void vr_scene_laser(void)
{
    D3D8DeviceState *s = &g_device_state;

    if (!g_vr_layers || g_cur_rt || g_screen_inset || !g_cur_ds || g_cur_ds != g_auto_ds ||
        !g_auto_ds->dsv || !s->rhi_default_rtv) {
        xbox_vr_scene_laser(NULL, NULL, 0, 0);
        return;
    }
    xbox_vr_scene_laser(s->rhi_default_rtv, g_auto_ds->dsv, act_w(), act_h());
}

static void fs_trace_frame_end(void);

static void present_resolve(void)
{
    fs_trace_frame_end();
    vr_scene_laser();
    d3d8_lights_flush("the present");   /* lights late: the last moment the frame allows */
    if (g_late_trace_n > 0)
        fprintf(stderr, "[D3D8] lights late trace %lu: the present\n", g_late_frames);
    g_late_trace_n = 0;
    g_late_frames++;
    d3d8_lights_frame_end();
    follow_vrr();
    two_d_tag_frame();
    vr_core_menu_frame((float)d3d8_GetGuestWidth(), (float)d3d8_GetGuestHeight());
    vr_diag_frame();
    present_scene();
    rhi_pass_tag("the scene");          /* the next frame's, in the GPU's time by pass */
    d3d8_display_frame_done();
    pc_scene_scale();
}

/* xbox_D3D8SetFullscreen: set by the window's thread, acted on here, on the
 * thread that presents, because the swap chain is not the window thread's
 * to change. */
static volatile LONG g_fullscreen;

void xbox_D3D8SetFullscreen(BOOL on)
{
    InterlockedExchange(&g_fullscreen, on ? 1 : 0);
}

/* Variable refresh only while the window owns its screen: windowed, the
 * compositor shows frames at the display's fixed rate whatever the swap
 * chain does, and presenting without waiting would only tear. */
static void follow_vrr(void)
{
    static int setting = -1, applied = -1;
    int want;

    if (setting < 0)
        setting = recomp_config_bool("RECOMP_VRR", "vrr", 1);
    want = setting && InterlockedCompareExchange(&g_fullscreen, 0, 0);
    if (want != applied) {
        applied = want;
        rhi_swapchain_set_vrr(want);
    }
}

/* Set while drawing something positioned in screen coordinates the title
 * worked out itself, rather than through its projection. See
 * d3d8_SetTwoDSqueeze. */
static BOOL g_2d_squeeze;
/* Whether the draw in hand is screen-space at all, widescreen or not: the
 * shader path's verdict before the widescreen gate. For the tag report. */
static BOOL g_2d_screen_space;
/* Where the title says its next screen-space draws belong
 * (xbox_D3D8SetTwoDPlacement), and which of its call sites they come from. */
static int      g_2d_placement = XBOX_D3D8_2D_AUTO;
static uint32_t g_2d_tag;
/* The edge a squeezed draw is anchored to: LEFT, RIGHT or CENTRE. The
 * title's placement for LEFT and RIGHT; chosen per draw for SIDE. */
static int      g_2d_anchor = XBOX_D3D8_2D_CENTRE;

/* The widescreen 2D squeeze (see apply_host_viewport) as a horizontal
 * factor about an anchor, both in host pixels of the scene. FALSE when no
 * squeeze applies to the draw in hand. The anchor is the middle of the
 * picture, or its left or right edge for a draw the title has pinned
 * there: a health bar in a 4:3 corner stays in the 16:9 corner.
 *
 * Everything that positions a 2D draw in pixels has to go through this
 * together. The viewport alone is not enough: a title that clips a menu
 * with a scissor rectangle hands it in the same 4:3 pixels, and a squeezed
 * draw under an unsqueezed scissor comes out cut off at the old edge --
 * TimeSplitters 2's character portraits and difficulty list both were. */
static BOOL two_d_squeeze(float *k_out, float *cx_out);

/* Hor+ by field of view (xbox_D3D8SetVerticalZoom): how much taller than
 * the title asked a 3D viewport on the screen is drawn, about the middle of
 * the picture. 1 is off. */
static float g_3d_vzoom = 1.0f;

/* The vertical zoom for the draw in hand, about cy_out in host pixels of
 * the scene, or FALSE: off, a screen-space draw, an offscreen target, or a
 * frame shown at 4:3. */
static BOOL three_d_vzoom(float *zoom_out, float *cy_out)
{
    if (g_3d_vzoom == 1.0f || g_2d_screen_space || g_cur_rt ||
        !g_device_state.height || !d3d8_display_wide_now())
        return FALSE;
    *zoom_out = g_3d_vzoom;
    *cy_out = (float)act_h() * 0.5f;
    return TRUE;
}

static void apply_host_viewport(void);

void xbox_D3D8SetVerticalZoom(float zoom)
{
    if (!(zoom >= 1.0f && zoom <= 4.0f))
        zoom = 1.0f;
    if (zoom == g_3d_vzoom)
        return;
    if (g_3d_vzoom == 1.0f)
        fprintf(stderr, "D3D8 display: the title widens its own field of view; 3D "
                "viewports are drawn %.4gx taller about the middle, which crops the "
                "rows that added\n", (double)zoom);
    g_3d_vzoom = zoom;
    apply_host_viewport();
}

static BOOL two_d_squeeze(float *k_out, float *cx_out)
{
    float k, span;

    if (!g_2d_squeeze || !g_device_state.height)
        return FALSE;
    /* Offscreen, only in the title's own picture of the frame: what is
     * drawn there reaches the screen stretched like everything else. Pro
     * Evolution Soccer 5 draws its match HUD into its scene texture. */
    if (g_cur_rt && !scene_sized(g_cur_rt->width, g_cur_rt->height))
        return FALSE;
    k = ((float)g_device_state.width * 9.0f) /
        ((float)g_device_state.height * 16.0f);
    if (!(k > 0.0f && k < 1.0f))
        return FALSE;
    *k_out = k;
    span = g_cur_rt ? (float)g_cur_rt->width * rt_scale_x()
                    : (float)act_w();
    if (g_2d_anchor == XBOX_D3D8_2D_LEFT)
        *cx_out = 0.0f;
    else if (g_2d_anchor == XBOX_D3D8_2D_RIGHT)
        *cx_out = span;
    else
        *cx_out = span * 0.5f;
    return TRUE;
}

/* Put the scene on the back buffer, immediately before presenting it.
 * Nothing to do while unscaled: the scene target is the back buffer, and
 * this is the one call that has to stay free in that case. */
/* xbox_D3D8SetWindowSize: the drawable's size in pixels, from the window's
 * owner, where there is no HWND to ask (a CAMetalLayer on Apple). */
static volatile LONG g_window_w, g_window_h;

void xbox_D3D8SetWindowSize(UINT width, UINT height)
{
    InterlockedExchange(&g_window_w, (LONG)width);
    InterlockedExchange(&g_window_h, (LONG)height);
}

/* The size the swap chain should be: the window's client area. FALSE when
 * nothing says (no window, or an owner that has not reported one yet). */
static BOOL window_size(const D3D8DeviceState *s, UINT *w, UINT *h)
{
#if defined(_WIN32)
    RECT rc;

    if (!s->hwnd || !GetClientRect(s->hwnd, &rc))
        return FALSE;
    *w = (UINT)(rc.right - rc.left);
    *h = (UINT)(rc.bottom - rc.top);
    return TRUE;
#else
    (void)s;
    *w = (UINT)InterlockedCompareExchange(&g_window_w, 0, 0);
    *h = (UINT)InterlockedCompareExchange(&g_window_h, 0, 0);
    return *w && *h;
#endif
}

static void present_scene(void)
{
    D3D8DeviceState *s = &g_device_state;
    D3D8DisplayFit fit;
    UINT w, h;

    if (!rhi_swapchain_view() || !s->rhi_scene_srv)
        return;

    /* Follow the window. DXGI stretches the back buffer to the client
     * rectangle whatever shape it is, which is the one way a scene that is
     * right all the way through still reaches the screen distorted. Keep
     * the buffer the size of the window and the stretch is the identity;
     * the fit below then puts bars around the picture instead. */
    if (window_size(s, &w, &h)) {
        if (w && h && (w != s->swap_width || h != s->swap_height)) {
            if (rhi_swapchain_resize(w, h) == 0) {
                s->swap_width = w;
                s->swap_height = h;
            }
            if (!rhi_swapchain_view())
                return;                 /* try again on the next frame */
        }
    }

    {
        UINT shape_w, shape_h;

        d3d8_display_output_shape(s->width, s->height, &shape_w, &shape_h);
        fit = d3d8_display_fit(shape_w, shape_h, s->swap_width, s->swap_height);
    }
    {
        /* RECOMP_D3D8_GRADE_IN_PLACE=1 (research, with RECOMP_D3D8_GRADE): the
         * grade blended onto the scene before the resolve, which then leaves
         * it out -- VR's way with a frame drawn straight to the headset,
         * here where a replayed frame can be compared with the resolve's
         * own grade. */
        static int in_place = -1;
        if (in_place < 0) {
            const char *v = getenv("RECOMP_D3D8_GRADE_IN_PLACE");
            in_place = v && *v == '1';
            if (in_place)
                fprintf(stderr, "[D3D8] display: the grade blended onto the scene before the resolve "
                        "(RECOMP_D3D8_GRADE_IN_PLACE, research)\n");
        }
        if (in_place && s->rhi_default_rtv &&
            d3d8_display_grade_in_place(s->rhi_default_rtv, s->width, s->height)) {
            static int said;
            d3d8_display_grade_done();
            if (!said++)
                fprintf(stderr, "[D3D8] display: a frame's grade blended onto its scene; the resolve "
                        "left it out\n");
        }
    }
    d3d8_display_resolve_part(s->rhi_scene_srv, s->width, s->height, act_w(), act_h(),
                              rhi_swapchain_view(), fit);
    d3d8_overlay_present(rhi_swapchain_view(), s->swap_width, s->swap_height, fit.x, fit.y, fit.h);
    d3d8_touch_draw(rhi_swapchain_view(), s->swap_width, s->swap_height);
    keep_presented();
}

/* The scissor rectangle, from the Xbox's D3DDevice_SetScissors. The host
 * keeps one: D3D11 applies one scissor per viewport, and what titles clip
 * with it -- a scrolling text box, a minimap -- is one rectangle. More than
 * one, or an exclusive scissor (draw outside the rectangles), cannot be
 * expressed here and is applied as no scissor, said once. Coordinates are
 * render-target pixels, as on the Xbox; when the host renders larger than
 * the guest they will need scaling, like the viewport. */
static BOOL       g_scissor_enabled;
static RhiRect    g_scissor;
static UINT       g_scissor_count;
static BOOL       g_scissor_exclusive;
static D3DRECT    g_scissor_rect;

void xbox_D3D8SetScissors(UINT count, BOOL exclusive, const D3DRECT *rects)
{
    static int said;

    if (!rects)
        count = 0;
    g_scissor_count = count;
    g_scissor_exclusive = exclusive;
    memset(&g_scissor_rect, 0, sizeof g_scissor_rect);
    if (count)
        g_scissor_rect = rects[0];
    g_scissor_enabled = count >= 1 && !exclusive;
    if (g_scissor_enabled) {
        g_scissor.left   = rects[0].x1;
        g_scissor.top    = rects[0].y1;
        g_scissor.right  = rects[0].x2;
        g_scissor.bottom = rects[0].y2;
    }
    if ((count > 1 || (count && exclusive)) && !said++)
        fprintf(stderr, "D3D8: SetScissors with %u rectangle(s)%s: the host applies at most "
                        "one inclusive rectangle\n", count, exclusive ? ", exclusive" : "");
}

BOOL xbox_D3D8GetScissors(UINT *count, BOOL *exclusive, D3DRECT *rect)
{
    if (count)     *count = g_scissor_count;
    if (exclusive) *exclusive = g_scissor_exclusive;
    if (rect)      *rect = g_scissor_rect;
    return g_scissor_count != 0;
}

BOOL d3d8_GetScissor(RhiRect *out)
{
    if (out) {
        float sx = rt_scale_x(), sy = rt_scale_y();
        float left = g_scissor.left * sx, right = g_scissor.right * sx;
        float k, cx;

        /* Stored as the title gave them, converted here, so the stored
         * rectangle stays comparable with anything else in guest pixels
         * and GetScissors keeps answering in the title's own units. */
        float top = g_scissor.top * sy, bottom = g_scissor.bottom * sy;
        float zoom, cy;

        if (two_d_squeeze(&k, &cx)) {
            left  = cx + (left  - cx) * k;
            right = cx + (right - cx) * k;
        }
        /* And a 3D draw's with its viewport (apply_host_viewport). */
        if (three_d_vzoom(&zoom, &cy)) {
            top    = cy + (top    - cy) * zoom;
            bottom = cy + (bottom - cy) * zoom;
        }
        out->left   = (int32_t)left;
        out->top    = (int32_t)top;
        out->right  = (int32_t)right;
        out->bottom = (int32_t)bottom;
    }
    /* VR: an eye sees the world through its own lens, not the title's
     * screen. A scissor a title works out for its 3D -- a portal's extent
     * on its own screen, to clip the room behind it -- is the wrong
     * rectangle in an eye, and cut buildings away with the sky showing
     * through. The eyes draw their 3D unclipped; 2D keeps its scissor. */
    /* Single pass is the same for the 3D, and for the HUD's 2D too: that is
     * drawn on its plane in the eyes, nowhere near the screen rectangle its
     * scissor names. Other 2D is drawn as on the screen and keeps it. */
    if (g_scissor_enabled && vr_eyes_on_screen() &&
        ((g_vr_pass == XBOX_D3D8_VR_PASS_EYE && !g_2d_screen_space) ||
         (g_vr_layers && xbox_vr_eyes_now() &&
          (!g_2d_screen_space ||
           (g_2d_placement >= XBOX_D3D8_2D_CENTRE && g_2d_placement <= XBOX_D3D8_2D_EDGE) ||
           (g_2d_placement >= XBOX_D3D8_2D_GUN_LEFT && g_2d_placement <= XBOX_D3D8_2D_WRIST_B))))) {
        static int said;
        if (!said++)
            fprintf(stderr, "[VR] the title scissors its 3D (%d,%d - %d,%d of its screen); "
                    "the eyes draw it unclipped\n", (int)g_scissor.left, (int)g_scissor.top,
                    (int)g_scissor.right, (int)g_scissor.bottom);
        return FALSE;
    }
    return g_scissor_enabled;
}
UINT d3d8_GetGuestHeight(void) { return g_guest_height ? g_guest_height : g_device_state.present_height; }

/* The host samples one point (one pixel wide) drawn now covers where
 * nothing hides it: each sample of its target's pixel, in each layer of a
 * layered scene that draws it (VR: both eyes; the scope's view sees only
 * its corner). A visibility test made of points counts in these. */
UINT d3d8_point_samples(void)
{
    UINT s = g_cur_rt && g_cur_rt->sample_count > 1 ? g_cur_rt->sample_count : 1;

    if (vr_eyes_on_screen() && g_vr_layers && xbox_vr_eyes_now())
        s *= 2;
    return s;
}
const DWORD         *d3d8_GetRenderStates(void) { return g_device_state.render_states; }
const DWORD         *d3d8_GetTSS(DWORD stage) { return (stage < MAX_TEXTURE_STAGES) ? g_device_state.tss[stage] : NULL; }
IDirect3DBaseTexture8 *d3d8_GetStageTexture(DWORD stage) { return (stage < 4) ? g_cur_textures[stage] : NULL; }
const D3DMATRIX     *d3d8_GetTransform(D3DTRANSFORMSTATETYPE type) {
    return ((DWORD)type < MAX_TRANSFORMS) ? &g_device_state.transforms[(DWORD)type] : NULL;
}

const D3DLIGHT8     *d3d8_GetLight(DWORD index) {
    return (index < MAX_LIGHTS) ? &g_device_state.lights[index] : NULL;
}

BOOL                 d3d8_GetLightEnable(DWORD index) {
    return (index < MAX_LIGHTS) ? g_device_state.light_enable[index] : FALSE;
}

const D3DMATERIAL8  *d3d8_GetMaterial(void) {
    return &g_device_state.material;
}

/* The vertex shader handle set (an FVF, or a program's handle). */
DWORD                d3d8_GetVertexShader(void) {
    return g_device_state.vertex_shader;
}

DWORD                d3d8_GetCurrentFVF(void) {
    return g_cur_vb ? ((D3D8VertexBuffer *)g_cur_vb)->fvf : 0;
}

UINT                 d3d8_GetNumLights(void) {
    return MAX_LIGHTS;
}

/* ================================================================
 * Device creation (the backend makes the device and swap chain)
 * ================================================================ */

static HRESULT create_device_and_swap_chain(
    D3D8DeviceState *state,
    D3DPRESENT_PARAMETERS *pp)
{
    RhiDeviceDesc dd;

    rhi_select_backend(NULL);
    memset(&dd, 0, sizeof(dd));
    dd.window = pp->hDeviceWindow;
    dd.width = pp->BackBufferWidth ? pp->BackBufferWidth : 640;
    dd.height = pp->BackBufferHeight ? pp->BackBufferHeight : 480;
    dd.buffer_count = pp->BackBufferCount ? pp->BackBufferCount : 1;
    dd.windowed = pp->Windowed ? 1 : 0;
#ifdef _DEBUG
    dd.debug = 1;
#endif
    /* A headset's runtime makes the device when this is a VR run (src/vr);
     * if that fails, the game is drawn to the window as without VR. */
    if (xbox_vr_prepare_device() && rhi_device_create(&dd) != 0) {
        fprintf(stderr, "[VR] the headset's runtime could not make the renderer's device; "
                "drawing to the window instead\n");
        rhi_device_destroy();
        xbox_vr_device_failed();
    } else if (rhi_device_ready()) {
        goto made;
    }
    if (rhi_device_create(&dd) != 0)
        return E_FAIL;
made:

    state->hwnd = pp->hDeviceWindow;

    /* The swap chain matches the window and the guest's presentation size;
     * the scene is whatever the display policy makes of it. */
    state->present_width = dd.width;
    state->present_height = dd.height;
    state->swap_width = dd.width;
    state->swap_height = dd.height;
    d3d8_display_scene_size(state->present_width, state->present_height,
                            &state->width, &state->height);

    return S_OK;
}

static HRESULT create_render_targets(D3D8DeviceState *state)
{
    RhiImageDesc depth_desc;
    HRESULT hr;

    {
        RhiImageDesc sd;

        /* An offscreen colour target the size of the scene, always, even
         * when that is the size the guest asked for. The swap chain
         * belongs to the window and the window can be any shape, so the
         * step that puts one on the other is where the picture is kept
         * from stretching -- and a path that only exists above scale 1 is
         * a path that is only right above scale 1. The cost when nothing
         * is scaled is one full-screen copy of a frame that was about to
         * be presented anyway.
         *
         * SHADER_RESOURCE because both the resolve and a title reading
         * back its own screen sample it. */
        memset(&sd, 0, sizeof sd);
        sd.type = RHI_IMAGE_2D;
        sd.width = state->width;
        sd.height = state->height;
        sd.depth = 1;
        sd.mip_levels = 1;
        sd.format = RHI_FORMAT_R8G8B8A8_UNORM;
        sd.samples = 1;
        sd.usage = RHI_USAGE_DEFAULT;
        sd.bind = RHI_BIND_RENDER_TARGET | RHI_BIND_SAMPLED;

        /* A headset drawn in one pass (see the VR section): the scene and
         * its depth are two layers, an eye each, for the whole run. */
        g_vr_layers = xbox_vr_single_pass() ? (xbox_vr_scope_layer() ? D3D8_VR_VIEWS : 2) : 0;
        if (g_vr_layers) {
            sd.depth = (UINT)g_vr_layers;
            /* The VR menu's ANTI-ALIASING: the scene and its depth drawn
             * with that many samples, resolved as each pass ends, so all
             * that reads them mid-frame reads them as before (rhi.h,
             * render_samples). */
            sd.render_samples = (uint32_t)xbox_vr_msaa();
        }

        hr = E_FAIL;
        state->rhi_scene_image = rhi_image_create(&sd, NULL);
        if (state->rhi_scene_image)
            state->rhi_default_rtv = rhi_view_create(state->rhi_scene_image,
                                                     RHI_VIEW_RENDER_TARGET,
                                                     vr_layers_desc(RHI_FORMAT_R8G8B8A8_UNORM));
        /* What reads "the screen" (the resolve, screen copies, captures)
         * reads the left eye: one layer, as a plain 2D view. */
        if (state->rhi_default_rtv)
            state->rhi_scene_srv = rhi_view_create(state->rhi_scene_image, RHI_VIEW_SAMPLED,
                                                   vr_layer_desc(RHI_FORMAT_R8G8B8A8_UNORM, 0));
        if (state->rhi_scene_srv)
            hr = S_OK;
        if (FAILED(hr))
            fprintf(stderr, "D3D8 display: the %ux%u scene target could not be "
                    "made (0x%08lX); nothing will be drawn\n",
                    state->width, state->height, (unsigned long)(uint32_t)hr);
    }
    if (FAILED(hr)) return hr;

    /* Create depth stencil */
    memset(&depth_desc, 0, sizeof(depth_desc));
    depth_desc.type = RHI_IMAGE_2D;
    depth_desc.width = state->width;
    depth_desc.height = state->height;
    depth_desc.depth = g_vr_layers ? (UINT)g_vr_layers : 1;
    depth_desc.render_samples = g_vr_layers ? (uint32_t)xbox_vr_msaa() : 0;
    depth_desc.mip_levels = 1;
    depth_desc.format = RHI_FORMAT_D24_UNORM_S8_UINT;
    depth_desc.samples = 1;
    depth_desc.usage = RHI_USAGE_DEFAULT;
    /* Sampled as well where the backend can, as a shadow map is: a title
     * that reads its depth back as colour gets it through
     * xbox_D3D8CopyDepthToTexture (d3d8_depthcopy.c). Depth-only if not. */
    depth_desc.bind = RHI_BIND_DEPTH | RHI_BIND_SAMPLED;

    state->depth_image = rhi_image_create(&depth_desc, NULL);
    if (!state->depth_image) {
        depth_desc.bind = RHI_BIND_DEPTH;
        state->depth_image = rhi_image_create(&depth_desc, NULL);
    }
    if (!state->depth_image) return E_FAIL;

    state->depth_view = rhi_view_create(state->depth_image, RHI_VIEW_DEPTH,
                                        vr_layers_desc(RHI_FORMAT_D24_UNORM_S8_UINT));
    if (!state->depth_view) return E_FAIL;
    if (g_vr_layers) {
        RhiImageDesc cd, dd;
        int samples;
        rhi_image_get_desc(state->rhi_scene_image, &cd);
        rhi_image_get_desc(state->depth_image, &dd);
        samples = cd.render_samples > 1 && cd.render_samples == dd.render_samples
                ? (int)cd.render_samples : 1;
        xbox_vr_msaa_now(samples);
        fprintf(stderr, "[VR] single pass: the scene is %ux%u, %d layers (an eye each, a scope), "
                "drawn with multiview; anti-aliasing %s (%d asked)\n", state->width, state->height,
                g_vr_layers, samples > 1 ? (samples == 4 ? "4x MSAA" : "2x MSAA") : "off",
                xbox_vr_msaa());
    }

    /* Bind default render targets */
    rhi_set_render_target(state->rhi_default_rtv, state->depth_view);

    return S_OK;
}

static void d3d8_init_default_states(D3D8DeviceState *state)
{
    /* Set Xbox D3D8 default render states */
    memset(state->render_states, 0, sizeof(state->render_states));
    state->render_states[D3DRS_ZENABLE]           = 1;
    state->render_states[D3DRS_FILLMODE]          = D3DFILL_SOLID;
    state->render_states[D3DRS_SHADEMODE]         = 2; /* D3DSHADE_GOURAUD */
    state->render_states[D3DRS_ZWRITEENABLE]      = TRUE;
    state->render_states[D3DRS_ALPHATESTENABLE]    = FALSE;
    state->render_states[D3DRS_SRCBLEND]          = D3DBLEND_ONE;
    state->render_states[D3DRS_DESTBLEND]         = D3DBLEND_ZERO;
    state->render_states[D3DRS_CULLMODE]          = D3DCULL_CCW;
    state->render_states[D3DRS_ZFUNC]             = D3DCMP_LESSEQUAL;
    state->render_states[D3DRS_ALPHAREF]          = 0;
    state->render_states[D3DRS_ALPHAFUNC]         = D3DCMP_ALWAYS;
    state->render_states[D3DRS_ALPHABLENDENABLE]   = FALSE;
    state->render_states[D3DRS_FOGENABLE]         = FALSE;
    state->render_states[D3DRS_STENCILENABLE]     = FALSE;
    state->render_states[D3DRS_COLORWRITEENABLE]  = 0x0F;
    /* Lit vertices take their diffuse and specular colours from the vertex
     * unless told otherwise: D3D's defaults, which a title that never sets
     * them is relying on. Zero (material) for all four drew Max Payne's
     * graphic novel under opaque covers. */
    state->render_states[D3DRS_COLORVERTEX]              = TRUE;
    state->render_states[D3DRS_DIFFUSEMATERIALSOURCE]    = 1;   /* D3DMCS_COLOR1 */
    state->render_states[D3DRS_SPECULARMATERIALSOURCE]   = 2;   /* D3DMCS_COLOR2 */
    state->render_states[D3DRS_AMBIENTMATERIALSOURCE]    = 0;   /* D3DMCS_MATERIAL */
    state->render_states[D3DRS_EMISSIVEMATERIALSOURCE]   = 0;

    /* Default viewport. In guest pixels, like every viewport a title sets
     * and reads back: the conversion to host pixels happens in
     * dev_SetViewport, and the initial host viewport is set explicitly at
     * the end of CreateDevice. */
    state->viewport.X = 0;
    state->viewport.Y = 0;
    state->viewport.Width = state->present_width;
    state->viewport.Height = state->present_height;
    state->viewport.MinZ = 0.0f;
    state->viewport.MaxZ = 1.0f;

    /* Default texture stage states, as D3D8 documents them: stage 0
     * modulates texture by diffuse, later stages are off, arguments are
     * TEXTURE then CURRENT, and each stage reads its own texcoord set.
     * They must be real values rather than 0: 0 is D3DTA_DIFFUSE, a valid
     * argument, so the pixel shader setup cannot treat 0 as "unset". */
    memset(state->tss, 0, sizeof(state->tss));
    for (int s = 0; s < MAX_TEXTURE_STAGES; s++) {
        state->tss[s][D3DTSS_COLOROP]       = s == 0 ? D3DTOP_MODULATE : D3DTOP_DISABLE;
        state->tss[s][D3DTSS_COLORARG1]     = D3DTA_TEXTURE;
        state->tss[s][D3DTSS_COLORARG2]     = D3DTA_CURRENT;
        state->tss[s][D3DTSS_ALPHAOP]       = s == 0 ? D3DTOP_SELECTARG1 : D3DTOP_DISABLE;
        state->tss[s][D3DTSS_ALPHAARG1]     = D3DTA_TEXTURE;
        state->tss[s][D3DTSS_ALPHAARG2]     = D3DTA_CURRENT;
        state->tss[s][D3DTSS_TEXCOORDINDEX] = (DWORD)s;
    }

    /* Identity matrices */
    for (int i = 0; i < MAX_TRANSFORMS; i++) {
        memset(&state->transforms[i], 0, sizeof(D3DMATRIX));
        state->transforms[i]._11 = 1.0f;
        state->transforms[i]._22 = 1.0f;
        state->transforms[i]._33 = 1.0f;
        state->transforms[i]._44 = 1.0f;
    }

    state->vertex_shader = 0;
    state->pixel_shader = 0;
    state->in_scene = FALSE;
}

/* ================================================================
 * IDirect3DDevice8 method implementations
 * ================================================================ */

static HRESULT __stdcall dev_QueryInterface(IDirect3DDevice8 *self, const IID *riid, void **ppv)
{
    (void)self; (void)riid; (void)ppv;
    return E_NOINTERFACE;
}

static ULONG __stdcall dev_AddRef(IDirect3DDevice8 *self)
{
    (void)self;
    return InterlockedIncrement(&g_device_state.ref_count);
}

static ULONG __stdcall dev_Release(IDirect3DDevice8 *self)
{
    (void)self;
    LONG ref = InterlockedDecrement(&g_device_state.ref_count);
    if (ref <= 0) {
        /* Cleanup subsystems first */
        up_ring_shutdown();
        d3d8_overlay_shutdown();
        d3d8_touch_shutdown();
        d3d8_clear_shutdown();
        d3d8_movie_shutdown();
        xbox_D3D8ScreenCopyShutdown();
        xbox_D3D8DepthCopyShutdown();
        d3d8_display_shutdown();
        d3d8_vsh_shutdown();
        d3d8_combiners_shutdown();
        d3d8_states_shutdown();
        d3d8_shaders_shutdown();

        /* Cleanup D3D11 resources */
        D3D8DeviceState *s = &g_device_state;
        if (g_cur_rt) { IDirect3DSurface8_Release(&g_cur_rt->iface); g_cur_rt = NULL; }
        if (g_cur_ds) { IDirect3DSurface8_Release(&g_cur_ds->iface); g_cur_ds = NULL; }
        if (g_auto_ds) { IDirect3DSurface8_Release(&g_auto_ds->iface); g_auto_ds = NULL; }
        interp_target_destroy();
        vr_layers_destroy();
        rhi_view_destroy(s->depth_view); s->depth_view = NULL;
        rhi_image_destroy(s->depth_image); s->depth_image = NULL;
        rhi_view_destroy(s->rhi_scene_srv); s->rhi_scene_srv = NULL;
        rhi_view_destroy(s->rhi_default_rtv); s->rhi_default_rtv = NULL;
        rhi_image_destroy(s->rhi_scene_image); s->rhi_scene_image = NULL;
        rhi_device_destroy();
        g_device_initialized = FALSE;
    }
    return (ULONG)ref;
}

static HRESULT __stdcall dev_GetDirect3D(IDirect3DDevice8 *self, IDirect3D8 **ppD3D8)
{
    (void)self; (void)ppD3D8;
    /* TODO: return the factory */
    return E_NOTIMPL;
}

static HRESULT __stdcall dev_GetDeviceCaps(IDirect3DDevice8 *self, void *pCaps)
{
    (void)self; (void)pCaps;
    /* TODO: fill with Xbox NV2A capabilities */
    return S_OK;
}

static HRESULT __stdcall dev_GetDisplayMode(IDirect3DDevice8 *self, void *pMode)
{
    (void)self; (void)pMode;
    return S_OK;
}

static HRESULT __stdcall dev_GetCreationParameters(IDirect3DDevice8 *self, void *pParams)
{
    (void)self; (void)pParams;
    return S_OK;
}

static HRESULT __stdcall dev_Reset(IDirect3DDevice8 *self, D3DPRESENT_PARAMETERS *pPP)
{
    (void)self; (void)pPP;
    /* TODO: resize swap chain */
    return S_OK;
}

static DWORD g_d3d_begin_count = 0;
static DWORD g_d3d_end_count = 0;
static DWORD g_d3d_clear_count = 0;
static DWORD g_d3d_draw_count = 0;
static DWORD g_d3d_settransform_count = 0;
static DWORD g_d3d_setrs_count = 0;
static DWORD g_d3d_settexture_count = 0;

static HRESULT __stdcall dev_Present(IDirect3DDevice8 *self, const RECT *src, const RECT *dst, HWND hWnd, void *pDirty)
{
    static DWORD frame_count = 0;
    static DWORD last_tick = 0;
    (void)self; (void)src; (void)dst; (void)hWnd; (void)pDirty;

    frame_count++;
    DWORD now = GetTickCount();
    if (last_tick == 0) last_tick = now;
    if (now - last_tick >= 2000) {
        fprintf(stderr, "  [D3D] %.1fs: %u present (%.1f fps), %u begin, %u end, "
                "%u clear, %u draw, %u xform, %u rs, %u tex\n",
                (now - last_tick) / 1000.0, frame_count,
                frame_count * 1000.0 / (now - last_tick),
                g_d3d_begin_count, g_d3d_end_count,
                g_d3d_clear_count, g_d3d_draw_count,
                g_d3d_settransform_count, g_d3d_setrs_count,
                g_d3d_settexture_count);
        fflush(stderr);
        frame_count = 0;
        g_d3d_begin_count = g_d3d_end_count = 0;
        g_d3d_clear_count = g_d3d_draw_count = 0;
        g_d3d_settransform_count = g_d3d_setrs_count = 0;
        g_d3d_settexture_count = 0;
        last_tick = now;
    }

    /* Pump Windows messages: the game's internal main loop drives rendering,
     * so our external message pump never runs. Process messages here to keep
     * the window responsive and handle input. */
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            ExitProcess(0);
        }
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    present_resolve();
    return (HRESULT)rhi_present(1);
}

static HRESULT __stdcall dev_GetBackBuffer(IDirect3DDevice8 *self, INT iBackBuffer, DWORD Type, IDirect3DSurface8 **ppSurface)
{
    (void)self; (void)iBackBuffer; (void)Type;

    if (!ppSurface) return E_INVALIDARG;

    /* The scene target, not the swap chain: that is what every draw went
     * to, and its size is the one the rest of the device reports. */
    if (!g_device_state.rhi_scene_image) return E_FAIL;

    *ppSurface = d3d8_surface_create(g_device_state.rhi_scene_image, 0, 0,
                                     g_device_state.width,
                                     g_device_state.height,
                                     D3DFMT_X8R8G8B8,
                                     D3DPOOL_DEFAULT, 0,
                                     D3DMULTISAMPLE_NONE, NULL, 0);
    return *ppSurface ? S_OK : E_OUTOFMEMORY;
}

static HRESULT __stdcall dev_BeginScene(IDirect3DDevice8 *self)
{
    (void)self;
    g_device_state.in_scene = TRUE;
    g_d3d_begin_count++;
    return S_OK;
}

static HRESULT __stdcall dev_EndScene(IDirect3DDevice8 *self)
{
    (void)self;
    g_device_state.in_scene = FALSE;
    g_d3d_end_count++;
    return S_OK;
}

/* Clear's rectangles in the target's host pixels, clipped to it. TRUE when
 * the clear is the whole target after all: no rectangles, or one that covers
 * it -- which is the native clear's fast path. */
#define CLEAR_MAX_RECTS 64
static BOOL clear_rects_to_host(DWORD count, const D3DRECT *rects, UINT w, UINT h,
                                RhiRect *out, UINT *n_out)
{
    float sx = rt_scale_x(), sy = rt_scale_y();
    DWORD i;
    UINT n = 0;

    *n_out = 0;
    if (!count || !rects)
        return TRUE;
    for (i = 0; i < count && n < CLEAR_MAX_RECTS; i++) {
        RhiRect r;

        r.left   = (int32_t)((float)rects[i].x1 * sx);
        r.top    = (int32_t)((float)rects[i].y1 * sy);
        r.right  = (int32_t)((float)rects[i].x2 * sx);
        r.bottom = (int32_t)((float)rects[i].y2 * sy);
        if (r.left < 0) r.left = 0;
        if (r.top < 0) r.top = 0;
        if (r.right > (int32_t)w) r.right = (int32_t)w;
        if (r.bottom > (int32_t)h) r.bottom = (int32_t)h;
        if (r.right <= r.left || r.bottom <= r.top)
            continue;                   /* nothing of it is on the target */
        if (r.left == 0 && r.top == 0 && r.right == (int32_t)w && r.bottom == (int32_t)h)
            return TRUE;                /* one of them is the whole target */
        out[n++] = r;
    }
    *n_out = n;
    return FALSE;
}

static HRESULT __stdcall dev_Clear(IDirect3DDevice8 *self, DWORD Count, const D3DRECT *pRects, DWORD Flags, D3DCOLOR Color, float Z, DWORD Stencil)
{
    RhiRect host_rects[CLEAR_MAX_RECTS];
    UINT n_rects = 0, target_w, target_h;
    float clear_color[4] = {
        ((Color >> 16) & 0xFF) / 255.0f,  /* R */
        ((Color >>  8) & 0xFF) / 255.0f,  /* G */
        ((Color >>  0) & 0xFF) / 255.0f,  /* B */
        ((Color >> 24) & 0xFF) / 255.0f,  /* A */
    };
    (void)self;
    g_d3d_clear_count++;
    if (g_vr_pass == XBOX_D3D8_VR_PASS_HUD)
        return S_OK;                    /* the HUD goes over transparent */
    if (!g_cur_rt || g_cur_ds == g_auto_ds)
        d3d8_lights_flush("a clear");   /* lights late: the scene they read is about to go */

    /* Clear the currently bound targets. With no depth surface bound there
     * is no depth to clear (SetRenderTarget). */
    RhiView *rtv = g_cur_rt ? g_cur_rt->rtv : g_device_state.rhi_default_rtv;
    RhiView *dsv = g_cur_ds ? g_cur_ds->dsv : NULL;

    /* With rectangles, only those parts of the target, in its own pixels
     * and whatever the viewport and the scissor say (d3d8_clear.c). A
     * rectangle that is the whole target, or none at all, is the native
     * clear below. */
    target_w = g_cur_rt ? g_cur_rt->width : act_w();
    target_h = g_cur_rt ? g_cur_rt->height : act_h();
    if (!clear_rects_to_host(Count, pRects, target_w, target_h, host_rects, &n_rects)) {
        /* A depth-only rectangle belongs to the 3D viewport it was worked
         * out for (Max Payne clears a portal's rectangle before drawing
         * through it), so under the vertical zoom it grows with that
         * viewport. One that clears colour is the title painting the
         * screen -- letterbox bars -- and stays where it was put. */
        if (!(Flags & D3DCLEAR_TARGET) && g_3d_vzoom != 1.0f && !g_cur_rt &&
            d3d8_display_wide_now()) {
            float cy = (float)target_h * 0.5f;
            UINT i;

            for (i = 0; i < n_rects; i++) {
                float t = cy + ((float)host_rects[i].top - cy) * g_3d_vzoom;
                float b = cy + ((float)host_rects[i].bottom - cy) * g_3d_vzoom;

                host_rects[i].top = t < 0.0f ? 0 : (int32_t)t;
                host_rects[i].bottom = b > (float)target_h ? (int32_t)target_h
                                                           : (int32_t)(b + 0.999f);
            }
        }
        if (n_rects &&
            d3d8_clear_rects(rtv, dsv, target_w, target_h, host_rects, n_rects,
                             (Flags & D3DCLEAR_TARGET) != 0, (Flags & D3DCLEAR_ZBUFFER) != 0,
                             (Flags & D3DCLEAR_STENCIL) != 0, clear_color, Z,
                             (uint8_t)Stencil) != 0) {
            static int said;
            if (!said++)
                fprintf(stderr, "D3D8: a Clear with rectangles could not be drawn; "
                        "it is not applied\n");
        }
        return S_OK;
    }

    if ((Flags & D3DCLEAR_TARGET) && rtv)
        rhi_clear_color(rtv, clear_color);

    if ((Flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL)) && dsv) {
        uint32_t clear_flags = 0;
        if (Flags & D3DCLEAR_ZBUFFER) clear_flags |= RHI_CLEAR_DEPTH;
        if (Flags & D3DCLEAR_STENCIL) clear_flags |= RHI_CLEAR_STENCIL;

        rhi_clear_depth(dsv, clear_flags, Z, (uint8_t)Stencil);
        if ((Flags & D3DCLEAR_ZBUFFER) && g_cur_ds == g_auto_ds)
            g_wbuffer.valid = 0;
    }

    return S_OK;
}

static HRESULT __stdcall dev_SetTransform(IDirect3DDevice8 *self, D3DTRANSFORMSTATETYPE State, const D3DMATRIX *pMatrix)
{
    (void)self;
    g_d3d_settransform_count++;
    if ((DWORD)State < MAX_TRANSFORMS && pMatrix) {
        g_device_state.transforms[(DWORD)State] = *pMatrix;
    }
    return S_OK;
}

static HRESULT __stdcall dev_GetTransform(IDirect3DDevice8 *self, D3DTRANSFORMSTATETYPE State, D3DMATRIX *pMatrix)
{
    (void)self;
    if ((DWORD)State < MAX_TRANSFORMS && pMatrix) {
        *pMatrix = g_device_state.transforms[(DWORD)State];
    }
    return S_OK;
}

static HRESULT __stdcall dev_SetRenderState(IDirect3DDevice8 *self, D3DRENDERSTATETYPE State, DWORD Value)
{
    static int always = -1;
    int changed = 1;

    (void)self;
    g_d3d_setrs_count++;
    if (always < 0) {
        const char *v = getenv("RECOMP_D3D8_PS_DIRTY_ALWAYS");
        always = v && v[0] == '1';
    }
    if ((DWORD)State < MAX_RENDER_STATES) {
        changed = g_device_state.render_states[(DWORD)State] != Value;
        g_device_state.render_states[(DWORD)State] = Value;
    }
    /* Mark combiner state dirty if any PS register combiner state changed --
     * changed, not only set: the parse it sends the next draw to re-reads
     * 1.5 KB of state and hashes it, and a title sets the same values again
     * between draws (2% of the Quest's game thread). The array is
     * written nowhere else, so an unchanged value leaves the parse's input
     * as it was. RECOMP_D3D8_PS_DIRTY_ALWAYS=1 marks every set, as before. */
    if ((DWORD)State >= D3DRS_PSFINALCOMBINERCONSTANT0 && (DWORD)State <= D3DRS_PSINPUTTEXTURE &&
        (changed || always)) {
        d3d8_combiners_mark_dirty();
    }
    return S_OK;
}

static HRESULT __stdcall dev_GetRenderState(IDirect3DDevice8 *self, D3DRENDERSTATETYPE State, DWORD *pValue)
{
    (void)self;
    if ((DWORD)State < MAX_RENDER_STATES && pValue) {
        *pValue = g_device_state.render_states[(DWORD)State];
    }
    return S_OK;
}

static HRESULT __stdcall dev_SetTextureStageState(IDirect3DDevice8 *self, DWORD Stage, D3DTEXTURESTAGESTATETYPE Type, DWORD Value)
{
    (void)self;
    if (Stage < MAX_TEXTURE_STAGES && (DWORD)Type < MAX_TSS_STATES) {
        g_device_state.tss[Stage][(DWORD)Type] = Value;
    }
    return S_OK;
}

static HRESULT __stdcall dev_GetTextureStageState(IDirect3DDevice8 *self, DWORD Stage, D3DTEXTURESTAGESTATETYPE Type, DWORD *pValue)
{
    (void)self;
    if (Stage < MAX_TEXTURE_STAGES && (DWORD)Type < MAX_TSS_STATES && pValue) {
        *pValue = g_device_state.tss[Stage][(DWORD)Type];
    }
    return S_OK;
}

/* What an empty stage samples: opaque white, so a register combiner that
 * reads the stage's texture register gets white, as the HLE's own
 * placeholder gave it before the device knew the stage was empty. The
 * fixed-function path does not sample it at all: a stage with no texture
 * that reads D3DTA_TEXTURE is disabled there (d3d8_shaders.c). */
static RhiView *empty_stage_view(void)
{
    static RhiView *view;
    static int tried;
    RhiImageDesc d;
    RhiSubresourceData init;
    RhiViewDesc vd;
    RhiImage *img;
    static const uint32_t white = 0xFFFFFFFFu;

    if (view || tried || !rhi_device_ready())
        return view;
    tried = 1;
    memset(&d, 0, sizeof d);
    d.type = RHI_IMAGE_2D;
    d.width = d.height = d.depth = d.mip_levels = d.samples = 1;
    d.format = RHI_FORMAT_B8G8R8A8_UNORM;
    d.bind = RHI_BIND_SAMPLED;
    init.data = &white;
    init.row_pitch = init.slice_pitch = 4;
    if (!(img = rhi_image_create(&d, &init)))
        return NULL;
    memset(&vd, 0, sizeof vd);
    vd.dim = RHI_VIEW_DIM_2D;
    vd.mip_count = vd.layer_count = 1;
    view = rhi_view_create(img, RHI_VIEW_SAMPLED, &vd);
    rhi_image_destroy(img);             /* the view holds it */
    return view;
}

static HRESULT __stdcall dev_SetTexture(IDirect3DDevice8 *self, DWORD Stage, IDirect3DBaseTexture8 *pTexture)
{
    (void)self;
    g_d3d_settexture_count++;
    if (Stage >= 4) return E_INVALIDARG;
    g_cur_textures[Stage] = pTexture;

    /* Bind SRV to pixel shader */
    if (pTexture) {
        RhiView *srv = d3d8_base_srv(pTexture);
        /* P8 textures bake a palette; record which stage palette they use
         * so SetPalette can re-bake them later. */
        if (d3d8_format_is_palettized(d3d8_base_format(pTexture)))
            d3d8_base_set_palette(pTexture, Stage);
        if (srv)
            rhi_set_textures(Stage, 1, &srv);
        /* Mark texture stage as active */
        if (g_device_state.tss[Stage][D3DTSS_COLOROP] == D3DTOP_DISABLE)
            g_device_state.tss[Stage][D3DTSS_COLOROP] = D3DTOP_MODULATE;
    } else {
        /* An empty stage. Its COLOROP is left as the title set it: whether
         * the stage takes part is decided per draw, from what it reads
         * (d3d8_shaders.c), not by overwriting the title's state here. */
        RhiView *empty = empty_stage_view();
        rhi_set_textures(Stage, 1, &empty);
    }
    return S_OK;
}

static HRESULT __stdcall dev_GetTexture(IDirect3DDevice8 *self, DWORD Stage, IDirect3DBaseTexture8 **ppTexture)
{
    (void)self;
    if (!ppTexture || Stage >= MAX_TEXTURE_STAGES) return E_INVALIDARG;
    *ppTexture = g_cur_textures[Stage];
    if (*ppTexture) IDirect3DBaseTexture8_AddRef(*ppTexture);
    return S_OK;
}

static HRESULT __stdcall dev_SetStreamSource(IDirect3DDevice8 *self, UINT StreamNumber, IDirect3DVertexBuffer8 *pStreamData, UINT Stride)
{
    (void)self;
    if (StreamNumber != 0) return S_OK; /* Only stream 0 supported */
    g_cur_vb = pStreamData;
    g_cur_vb_stride = Stride;

    if (pStreamData) {
        D3D8VertexBuffer *vb = (D3D8VertexBuffer *)pStreamData;
        rhi_set_vertex_buffer(0, vb->buffer, Stride, 0);
    }
    return S_OK;
}

static HRESULT __stdcall dev_GetStreamSource(IDirect3DDevice8 *self, UINT StreamNumber, IDirect3DVertexBuffer8 **ppStreamData, UINT *pStride)
{
    (void)self;
    if (!ppStreamData || StreamNumber != 0) return E_INVALIDARG;
    *ppStreamData = g_cur_vb;
    if (*ppStreamData) (*ppStreamData)->lpVtbl->AddRef(*ppStreamData);
    if (pStride) *pStride = g_cur_vb_stride;
    return S_OK;
}

static HRESULT __stdcall dev_SetIndices(IDirect3DDevice8 *self, IDirect3DIndexBuffer8 *pIndexData, UINT BaseVertexIndex)
{
    (void)self;
    g_cur_ib = pIndexData;
    g_cur_ib_base_vertex = BaseVertexIndex;

    if (pIndexData) {
        D3D8IndexBuffer *ib = (D3D8IndexBuffer *)pIndexData;
        rhi_set_index_buffer(ib->buffer, ib->format == D3DFMT_INDEX32 ? 32 : 16, 0);
    }
    return S_OK;
}

static HRESULT __stdcall dev_GetIndices(IDirect3DDevice8 *self, IDirect3DIndexBuffer8 **ppIndexData, UINT *pBaseVertexIndex)
{
    (void)self;
    if (!ppIndexData) return E_INVALIDARG;
    *ppIndexData = g_cur_ib;
    if (*ppIndexData) (*ppIndexData)->lpVtbl->AddRef(*ppIndexData);
    if (pBaseVertexIndex) *pBaseVertexIndex = g_cur_ib_base_vertex;
    return S_OK;
}

static uint32_t map_primitive_type(D3DPRIMITIVETYPE pt, UINT count, UINT *out_count)
{
    switch (pt) {
    case D3DPT_TRIANGLELIST:  *out_count = count * 3; return RHI_TOPOLOGY_TRIANGLES;
    case D3DPT_TRIANGLESTRIP: *out_count = count + 2; return RHI_TOPOLOGY_TRIANGLE_STRIP;
    case D3DPT_TRIANGLEFAN:   *out_count = count * 3; return RHI_TOPOLOGY_TRIANGLES;
    case D3DPT_LINELIST:      *out_count = count * 2; return RHI_TOPOLOGY_LINES;
    case D3DPT_LINESTRIP:     *out_count = count + 1; return RHI_TOPOLOGY_LINE_STRIP;
    case D3DPT_POINTLIST:     *out_count = count;     return RHI_TOPOLOGY_POINTS;
    case D3DPT_QUADLIST:      *out_count = count * 6; return RHI_TOPOLOGY_TRIANGLES;
    default:                  *out_count = 0;          return RHI_TOPOLOGY_UNDEFINED;
    }
}

/* ================================================================
 * Triangle fan / quad list → triangle list conversion
 *
 * D3D11 doesn't support triangle fans or quad lists.
 * Convert vertex data in-place to triangle list.
 * Returns malloc'd buffer (caller must free) or NULL if no conversion needed.
 * ================================================================ */

static void *convert_fan_or_quad(D3DPRIMITIVETYPE pt, const void *src,
                                  UINT prim_count, UINT stride,
                                  UINT *out_vertex_count)
{
    BYTE *dst;
    const BYTE *s = (const BYTE *)src;
    UINT i;

    if (pt == D3DPT_TRIANGLEFAN) {
        /* Fan: vertex 0 is the hub, each triangle is (0, i+1, i+2) */
        UINT tri_verts = prim_count * 3;
        dst = (BYTE *)malloc(tri_verts * stride);
        if (!dst) return NULL;

        for (i = 0; i < prim_count; i++) {
            memcpy(dst + (i * 3 + 0) * stride, s, stride);                      /* v0 (hub) */
            memcpy(dst + (i * 3 + 1) * stride, s + (i + 1) * stride, stride);   /* v[i+1] */
            memcpy(dst + (i * 3 + 2) * stride, s + (i + 2) * stride, stride);   /* v[i+2] */
        }
        *out_vertex_count = tri_verts;
        return dst;
    }

    if (pt == D3DPT_QUADLIST) {
        /* Quad list: each quad (v0,v1,v2,v3) → 2 triangles (v0,v1,v2), (v0,v2,v3) */
        UINT tri_verts = prim_count * 6;
        dst = (BYTE *)malloc(tri_verts * stride);
        if (!dst) return NULL;

        for (i = 0; i < prim_count; i++) {
            const BYTE *q = s + i * 4 * stride;
            memcpy(dst + (i * 6 + 0) * stride, q + 0 * stride, stride);  /* v0 */
            memcpy(dst + (i * 6 + 1) * stride, q + 1 * stride, stride);  /* v1 */
            memcpy(dst + (i * 6 + 2) * stride, q + 2 * stride, stride);  /* v2 */
            memcpy(dst + (i * 6 + 3) * stride, q + 0 * stride, stride);  /* v0 */
            memcpy(dst + (i * 6 + 4) * stride, q + 2 * stride, stride);  /* v2 */
            memcpy(dst + (i * 6 + 5) * stride, q + 3 * stride, stride);  /* v3 */
        }
        *out_vertex_count = tri_verts;
        return dst;
    }

    return NULL; /* no conversion needed */
}

/* ================================================================
 * DrawPrimitiveUP ring buffers
 *
 * Instead of creating and destroying a D3D11 buffer on every UP draw,
 * append into a persistent dynamic buffer with the discard /
 * no-overwrite discipline: NO_OVERWRITE while there is room, DISCARD
 * at the wrap, which renames the buffer underneath draws already
 * submitted so they keep their data. One ring holds vertices, one
 * holds indices; the indexed draw used to create and release two
 * immutable buffers per call, ~700 a frame in TimeSplitters 2's level.
 * ================================================================ */

#define UP_RING_BUFFER_SIZE (4 * 1024 * 1024)  /* 4MB per ring */

typedef struct UpRing {
    RhiBuffer *buffer;
    UINT       offset;
    UINT       bind;      /* RHI_BIND_VERTEX or RHI_BIND_INDEX */
    UINT       wraps;     /* how often the ring started over */
} UpRing;

static UpRing g_up_vertex_ring = { NULL, 0, RHI_BIND_VERTEX, 0 };
static UpRing g_up_index_ring  = { NULL, 0, RHI_BIND_INDEX, 0 };

static HRESULT up_ring_init(UpRing *ring)
{
    RhiBufferDesc bd;
    memset(&bd, 0, sizeof(bd));
    bd.size = UP_RING_BUFFER_SIZE;
    bd.usage = RHI_USAGE_DYNAMIC;
    bd.bind = ring->bind;
    bd.cpu_access = RHI_CPU_WRITE;
    ring->buffer = rhi_buffer_create(&bd, NULL);
    return ring->buffer ? S_OK : E_FAIL;
}

static void up_ring_release(UpRing *ring)
{
    rhi_buffer_destroy(ring->buffer);
    ring->buffer = NULL;
    ring->offset = 0;
}

static void up_ring_shutdown(void)
{
    up_ring_release(&g_up_vertex_ring);
    up_ring_release(&g_up_index_ring);
}

/* A draw from the caller's own arrays binds its ring at offset 0 and says
 * where its data is with the draw's first vertex and first index, so two
 * such draws with the same vertex size bind nothing new between them: the
 * backend rebinds a buffer only when the buffer, its offset or its stride
 * changes. Bound at the data's own offset, as it used to be, every draw
 * bound both its buffers again -- and a title drawn through the
 * D3D8 replacements draws everything this way (TimeSplitters 2: 150 to 400
 * draws a frame). For that the vertices start at a whole number of
 * vertices into the ring. RECOMP_D3D8_UP_STABLE_BIND=0 for the old way. */
static int up_stable_bind(void)
{
    static int on = -1;

    if (on < 0) {
        const char *v = getenv("RECOMP_D3D8_UP_STABLE_BIND");
        on = !(v && v[0] == '0');
    }
    return on;
}

/* Append data to a ring, returns its byte offset: a multiple of `align`
 * where that is over 1. Returns (UINT)-1 on failure. */
static UINT up_ring_upload(UpRing *ring, const void *data, UINT size, UINT align)
{
    void *mapped;
    uint32_t map_type;
    UINT offset;

    if (!ring->buffer) {
        if (FAILED(up_ring_init(ring))) return (UINT)-1;
    }

    if (size > UP_RING_BUFFER_SIZE) return (UINT)-1;

    if (align > 1 && ring->offset % align)
        ring->offset += align - ring->offset % align;

    /* Wrap around if not enough space */
    if (ring->offset + size > UP_RING_BUFFER_SIZE) {
        ring->offset = 0;
        ring->wraps++;
        map_type = RHI_MAP_WRITE_DISCARD;
    } else {
        map_type = RHI_MAP_WRITE_NO_OVERWRITE;
    }

    mapped = rhi_buffer_map(ring->buffer, map_type);
    if (!mapped) return (UINT)-1;

    offset = ring->offset;
    memcpy((BYTE *)mapped + offset, data, size);

    rhi_buffer_unmap(ring->buffer);

    ring->offset = (offset + size + 15) & ~15;  /* 16-byte align */
    return offset;
}

/* RECOMP_D3D8_STAGE0_PROBE=<n>: the host image bound at texture stage 0
 * for the n-th draw since the device was made, read back and written as
 * stage0_draw<n>.bmp in the working directory. It reads what the GPU will
 * sample, through rhi_image_readback, so the same probe run under two
 * backends says whether they were given the same texels -- the question
 * that separates an upload fault from a sampling or shading one. */
static void stage0_probe(void)
{
    static long want = -2, n;
    RhiImage *img;
    RhiImageDesc d;
    uint8_t *px;
    char path[64];
    FILE *f;

    if (want == -2) {
        const char *v = getenv("RECOMP_D3D8_STAGE0_PROBE");
        want = (v && *v) ? atol(v) : -1;
    }
    if (want < 0 || n++ != want)
        return;
    img = g_cur_textures[0] ? d3d8_base_resource(g_cur_textures[0]) : NULL;
    if (!img) {
        fprintf(stderr, "D3D8 stage 0 probe: draw %ld has no texture at stage 0\n", want);
        return;
    }
    rhi_image_get_desc(img, &d);
    if (d.type != RHI_IMAGE_2D || rhi_format_row_pitch(d.format, d.width) != d.width * 4u) {
        fprintf(stderr, "D3D8 stage 0 probe: draw %ld's texture is format %u; only 32-bit "
                "2D images are written\n", want, (unsigned)d.format);
        return;
    }
    px = (uint8_t *)malloc((size_t)d.width * d.height * 4u);
    if (!px || rhi_image_readback(img, 0, px, d.width * 4u) != 0) {
        free(px);
        return;
    }
    snprintf(path, sizeof path, "stage0_draw%ld.bmp", want);
    if ((f = fopen(path, "wb")) != NULL) {
        uint8_t hdr[54];
        UINT y, x;
        memset(hdr, 0, sizeof hdr);
        hdr[0] = 'B'; hdr[1] = 'M';
        *(uint32_t *)(hdr + 2) = 54u + d.width * d.height * 4u;
        *(uint32_t *)(hdr + 10) = 54;
        *(uint32_t *)(hdr + 14) = 40;
        *(int32_t *)(hdr + 18) = (int32_t)d.width;
        *(int32_t *)(hdr + 22) = (int32_t)d.height;
        *(uint16_t *)(hdr + 26) = 1;
        *(uint16_t *)(hdr + 28) = 32;
        fwrite(hdr, 1, sizeof hdr, f);
        for (y = d.height; y-- > 0; )           /* bottom-up; the bytes as the image holds them */
            for (x = 0; x < d.width; x++)
                fwrite(px + ((size_t)y * d.width + x) * 4u, 1, 4, f);
        fclose(f);
        fprintf(stderr, "D3D8 stage 0 probe: draw %ld, %ux%u format %u, written to %s\n",
                want, d.width, d.height, (unsigned)d.format, path);
    }
    free(px);
}

/* A draw that samples the render target it is drawing into.
 *
 * The NV2A allows it, and titles use it for a full-screen pass that reads
 * each pixel and writes it back changed: BLiNX renders its shadow volumes
 * into the scene's alpha channel, then draws one quad over the scene with
 * the scene itself bound at stage 0 to darken what the volumes marked.
 * D3D11 does not: a view of the bound render target is dropped as a shader
 * input (rebind_stage_srvs clears it on purpose, so the stage is not left
 * pointing at it), and the stage reads zeros -- so the quad wrote black over
 * the whole level, every frame, and only what was drawn after it showed.
 *
 * Each pixel of such a pass reads only its own texel, so the target as it
 * stood before the draw is exactly what the hardware reads. Copy it into a
 * scratch image of the same size and format and bind that for this draw.
 * A target that is a level other than 0, or a format the copy refuses, is
 * left as it was. */
static struct {
    RhiImage     *img;
    RhiView      *srv;
    RhiImageDesc  desc;
} g_feedback;
static unsigned long g_feedback_copies;

static int feedback_scratch(RhiImage *target)
{
    RhiImageDesc d;
    RhiViewDesc vd;

    rhi_image_get_desc(target, &d);
    if (d.type != RHI_IMAGE_2D || (d.samples && d.samples > 1) || d.cube)
        return 0;
    if (g_feedback.img && g_feedback.desc.width == d.width &&
        g_feedback.desc.height == d.height && g_feedback.desc.format == d.format)
        return 1;
    if (g_feedback.srv) rhi_view_destroy(g_feedback.srv);
    if (g_feedback.img) rhi_image_destroy(g_feedback.img);
    g_feedback.srv = NULL;
    g_feedback.img = NULL;
    g_feedback.desc = d;
    d.depth = 1;
    d.mip_levels = 1;
    d.samples = 1;
    d.sample_quality = 0;
    d.usage = 0;
    d.cpu_access = 0;
    d.bind = RHI_BIND_SAMPLED;
    if (!(g_feedback.img = rhi_image_create(&d, NULL)))
        return 0;
    memset(&vd, 0, sizeof vd);
    vd.dim = RHI_VIEW_DIM_2D;
    vd.mip_count = 1;
    vd.layer_count = 1;
    g_feedback.srv = rhi_view_create(g_feedback.img, RHI_VIEW_SAMPLED, &vd);
    if (!g_feedback.srv) {
        rhi_image_destroy(g_feedback.img);
        g_feedback.img = NULL;
        return 0;
    }
    return 1;
}

/* Bind the copy on every stage that holds the current target. Returns the
 * stages it bound, for feedback_end. */
static DWORD feedback_begin(void)
{
    RhiImage *target = g_cur_rt ? g_cur_rt->image : NULL;
    DWORD stage, mask = 0;

    if (!target || g_cur_rt->subresource != 0)
        return 0;
    for (stage = 0; stage < MAX_TEXTURE_STAGES; stage++) {
        if (!g_cur_textures[stage] || d3d8_base_resource(g_cur_textures[stage]) != target)
            continue;
        if (!mask) {
            if (!feedback_scratch(target) || rhi_image_copy(g_feedback.img, target) != 0) {
                static int said;
                if (!said++)
                    fprintf(stderr, "D3D8: a draw samples its own render target and the "
                            "target could not be copied; that stage reads black\n");
                return 0;
            }
            if (!g_feedback_copies++)
                fprintf(stderr, "D3D8: a draw samples its own render target (stage %lu); "
                        "it reads a copy taken just before the draw\n", (unsigned long)stage);
        }
        rhi_set_textures(stage, 1, &g_feedback.srv);
        mask |= 1u << stage;
    }
    return mask;
}

/* Back to what rebind_stage_srvs leaves for a stage holding the target:
 * nothing bound, which is all D3D11 allows while it is the target. */
static void feedback_end(DWORD mask)
{
    DWORD stage;

    for (stage = 0; mask; stage++, mask >>= 1)
        if (mask & 1u) {
            RhiView *none = NULL;
            rhi_set_textures(stage, 1, &none);
        }
}

/* Lights late (d3d8_lights.c): what the lights must not land on is drawn
 * after them -- 2D on the screen that the title places (its HUD, a picture
 * stretched over the screen) or that tests no depth (a fade, a flash, the
 * pause dim), and writes none. Not a glow (a light itself) nor a sprite
 * tested against the world's depth (it is in the world, and lit as the
 * world is). 2D that writes depth stays before the pass, which leaves its
 * pixels alone where that depth is nearer than the world's near plane
 * (TimeSplitters 2's HUD, at 0.001): drawn after, it would take the depth
 * back into a pass of its own (rhi_vulkan.c, depth_free_join). Called with
 * the draw's own state bound; TRUE when the pass was drawn here, which
 * leaves that state changed for the caller to bind again. */
/* Research (lights late): one frame in 900 with a pass queued, each draw
 * from there to the present, a line each (at most 48): which one drew the
 * pass and what came after it -- what keeps the depth in the frame's last
 * pass. */
/* The draw's vertices when they are the caller's (DrawPrimitiveUP and the
 * indexed one), for the trace: its first vertex's first four floats. */
static const void *g_late_v;
static UINT        g_late_stride;

static void late_trace(BOOL flush, UINT n)
{
    const DWORD *rs = g_device_state.render_states;

    if (d3d8_lights_queued() && !g_late_trace_n && g_late_frames % 900 == 450 &&
        g_late_traced != g_late_frames) {
        g_late_trace_n = 48;
        g_late_traced = g_late_frames;
    }
    if (g_late_trace_n <= 0)
        return;
    g_late_trace_n--;
    fprintf(stderr, "[D3D8] lights late trace %lu: %s %s placement %d tag %d, %u vertices, z %lu write %lu "
            "func %lu stencil %lu, blend %lu %lu-%lu alpha test %lu, %s, %s%s%s%s\n", g_late_frames,
            g_2d_screen_space ? "2D" : "3D", d3d8_shaders_draw_is_program() ? "program" : "fixed",
            g_2d_placement, (int)xbox_vr_draw_tag(), n, (unsigned long)rs[D3DRS_ZENABLE],
            (unsigned long)rs[D3DRS_ZWRITEENABLE], (unsigned long)rs[D3DRS_ZFUNC],
            (unsigned long)rs[D3DRS_STENCILENABLE], (unsigned long)rs[D3DRS_ALPHABLENDENABLE],
            (unsigned long)rs[D3DRS_SRCBLEND], (unsigned long)rs[D3DRS_DESTBLEND],
            (unsigned long)rs[D3DRS_ALPHATESTENABLE], g_cur_textures[0] ? "textured" : "untextured",
            g_cur_rt ? "offscreen" : "the scene", g_cur_ds == g_auto_ds ? "" : ", other depth",
            d3d8_lights_queued() ? ", queued" : "", flush ? ", DRAWS THE LIGHTS FIRST" : "");
    if (g_late_v && g_late_stride >= 16) {
        const float *f = (const float *)g_late_v;
        UINT k;
        fprintf(stderr, "[D3D8] lights late trace %lu:   first vertex %g %g %g %g\n", g_late_frames,
                (double)f[0], (double)f[1], (double)f[2], (double)f[3]);
        if (rs[D3DRS_ZWRITEENABLE] && n <= 36) {
            /* A 2D draw that writes depth: where all of it is. */
            fprintf(stderr, "[D3D8] lights late trace %lu:   x,y,z:", g_late_frames);
            for (k = 0; k < n; k++) {
                const float *v = (const float *)((const uint8_t *)g_late_v + (size_t)k * g_late_stride);
                fprintf(stderr, " %g,%g,%g", (double)v[0], (double)v[1], (double)v[2]);
            }
            fprintf(stderr, "\n");
        }
    }
}

static BOOL lights_before_draw(UINT n)
{
    const DWORD *rs = g_device_state.render_states;
    int p = g_2d_placement;
    /* The HUD (2D the title places as such), or a fade: untextured 2D over
     * the picture that tests no depth. Not a textured overlay that tests
     * none (TimeSplitters 2's full-screen glare, drawn before its gun): the
     * lights on it are as good as under it, and drawn there the gun after
     * it took the depth back into a pass of its own (the headset's A/B:
     * 0.35 ms saved; drawn at the present, 1.83). */
    BOOL hud = (p >= XBOX_D3D8_2D_CENTRE && p <= XBOX_D3D8_2D_EDGE) ||
               (p >= XBOX_D3D8_2D_GUN_LEFT && p <= XBOX_D3D8_2D_WRIST_B);
    BOOL fade = (p == XBOX_D3D8_2D_AUTO || p == XBOX_D3D8_2D_STRETCH) && !g_cur_textures[0] &&
                (!rs[D3DRS_ZENABLE] || rs[D3DRS_ZFUNC] == D3DCMP_ALWAYS);
    BOOL flush = d3d8_lights_queued() && d3d8_lights_late_level() < 2 && g_2d_screen_space &&
                 (hud || fade) && !(rs[D3DRS_ZENABLE] && rs[D3DRS_ZWRITEENABLE]);

    late_trace(flush, n);
    g_late_v = NULL;
    if (!flush)
        return FALSE;
    d3d8_lights_flush("2D");
    return TRUE;
}

static HRESULT __stdcall dev_DrawPrimitive(IDirect3DDevice8 *self, D3DPRIMITIVETYPE PrimitiveType, UINT StartVertex, UINT PrimitiveCount)
{
    (void)self;
    g_d3d_draw_count++;
    uint32_t topology;
    UINT vertex_count;

    topology = map_primitive_type(PrimitiveType, PrimitiveCount, &vertex_count);
    if (vertex_count == 0) return E_INVALIDARG;
    g_vr_2d_known = g_vr_2d_full = FALSE;   /* no vertices read here (xbox_D3D8VrSkipDraw) */

    /* Prepare pipeline: shaders, input layout, constant buffers, render states */
    d3d8_shaders_prepare_draw(g_device_state.vertex_shader);  /* VS, then the combiner PS or the fixed-function one */
    d3d8_states_apply();

    rhi_set_topology(topology);
    if (lights_before_draw(vertex_count)) {         /* its pass changed what was bound: bound again */
        d3d8_shaders_prepare_draw(g_device_state.vertex_shader);
        d3d8_states_apply();
        rhi_set_topology(topology);
    }
    stage0_probe();
    {
        DWORD fb = feedback_begin();
        BOOL vr_skip = xbox_D3D8VrSkipDraw();
        vr_diag_draw(NULL, 0, vertex_count, vr_skip);
        if (!vr_skip)
            vr_draw_now(0, vertex_count, StartVertex, 0);
        vr_haze_end();
        feedback_end(fb);
    }
    return S_OK;
}

static HRESULT __stdcall dev_DrawIndexedPrimitive(IDirect3DDevice8 *self, D3DPRIMITIVETYPE PrimitiveType, UINT MinVertexIndex, UINT NumVertices, UINT StartIndex, UINT PrimitiveCount)
{
    (void)self; (void)MinVertexIndex; (void)NumVertices;
    g_d3d_draw_count++;
    uint32_t topology;
    UINT index_count;

    topology = map_primitive_type(PrimitiveType, PrimitiveCount, &index_count);
    if (index_count == 0) return E_INVALIDARG;
    g_vr_2d_known = g_vr_2d_full = FALSE;   /* no vertices read here (xbox_D3D8VrSkipDraw) */

    /* Vertex shader: try programmable VS first, fall back to FVF fixed-function */
    d3d8_shaders_prepare_draw(g_device_state.vertex_shader);  /* VS, then the combiner PS or the fixed-function one */
    d3d8_states_apply();

    rhi_set_topology(topology);
    if (lights_before_draw(index_count)) {         /* its pass changed what was bound: bound again */
        d3d8_shaders_prepare_draw(g_device_state.vertex_shader);
        d3d8_states_apply();
        rhi_set_topology(topology);
    }
    stage0_probe();
    {
        DWORD fb = feedback_begin();
        BOOL vr_skip = xbox_D3D8VrSkipDraw();
        vr_diag_draw(NULL, 0, index_count, vr_skip);
        if (!vr_skip)
            vr_draw_now(1, index_count, StartIndex, (int32_t)g_cur_ib_base_vertex);
        vr_haze_end();
        feedback_end(fb);
    }
    return S_OK;
}

UINT d3d8_up_vertices_read(D3DPRIMITIVETYPE type, UINT prims)
{
    UINT n;

    map_primitive_type(type, prims, &n);
    if (!n)
        return 0;
    /* map_primitive_type counts what is drawn; fans and quads are expanded
     * from fewer caller vertices (convert_fan_or_quad). */
    if (type == D3DPT_TRIANGLEFAN)
        return prims + 2;
    if (type == D3DPT_QUADLIST)
        return prims * 4;
    return n;
}

UINT d3d8_up_indices_read(D3DPRIMITIVETYPE type, UINT prims)
{
    UINT n;

    /* The indexed draw converts nothing: it reads what it draws. */
    map_primitive_type(type, prims, &n);
    return n;
}

static HRESULT __stdcall dev_DrawPrimitiveUP(IDirect3DDevice8 *self, D3DPRIMITIVETYPE PrimitiveType, UINT PrimitiveCount, const void *pVertexData, UINT VertexStreamZeroStride)
{
    (void)self;
    g_d3d_draw_count++;
    uint32_t topology;
    UINT vertex_count, vb_size, ring_offset, first_vertex;
    const void *draw_data = pVertexData;
    void *converted = NULL;

    if (!pVertexData || !VertexStreamZeroStride) return E_INVALIDARG;

    topology = map_primitive_type(PrimitiveType, PrimitiveCount, &vertex_count);
    if (vertex_count == 0) return E_INVALIDARG;

    /* Convert triangle fans and quad lists to triangle lists */
    if (PrimitiveType == D3DPT_TRIANGLEFAN || PrimitiveType == D3DPT_QUADLIST) {
        converted = convert_fan_or_quad(PrimitiveType, pVertexData,
                                         PrimitiveCount, VertexStreamZeroStride,
                                         &vertex_count);
        /* Without the converted copy, vertex_count is the triangle-list count
         * and would read past the caller's vertices. */
        if (!converted) return E_OUTOFMEMORY;
        draw_data = converted;
    }

    vb_size = vertex_count * VertexStreamZeroStride;

    /* Upload to ring buffer */
    ring_offset = up_ring_upload(&g_up_vertex_ring, draw_data, vb_size,
                                 up_stable_bind() ? VertexStreamZeroStride : 1);
    if (converted) free(converted);

    if (ring_offset == (UINT)-1) return E_OUTOFMEMORY;

    /* Bind the ring: at 0, the draw starting at the data's vertex
     * (up_stable_bind), or at the data's own offset. */
    first_vertex = up_stable_bind() ? ring_offset / VertexStreamZeroStride : 0;
    rhi_set_vertex_buffer(0, g_up_vertex_ring.buffer, VertexStreamZeroStride,
                          up_stable_bind() ? 0 : ring_offset);

    /* Vertex shader: try programmable VS first, fall back to FVF fixed-function */
    d3d8_shaders_prepare_draw(g_device_state.vertex_shader);  /* VS, then the combiner PS or the fixed-function one */

    /* Where a screen-space draw goes in widescreen: squeezed to 4:3 with
     * the HUD, or spanning the picture like a backdrop or a fade. After
     * prepare_draw, which is what decides whether this is a screen-space
     * draw at all. */
    d3d8_place_2d_draw(pVertexData, VertexStreamZeroStride, vertex_count);
    d3d8_states_apply();

    rhi_set_topology(topology);
    g_late_v = pVertexData;
    g_late_stride = VertexStreamZeroStride;
    if (lights_before_draw(vertex_count)) {         /* its pass changed what was bound: bound again */
        d3d8_shaders_prepare_draw(g_device_state.vertex_shader);
        d3d8_place_2d_draw(pVertexData, VertexStreamZeroStride, vertex_count);
        d3d8_states_apply();
        rhi_set_topology(topology);
    }
    stage0_probe();
    {
        DWORD fb = feedback_begin();
        BOOL vr_skip = xbox_D3D8VrSkipDraw();
        vr_diag_draw(pVertexData, VertexStreamZeroStride, vertex_count, vr_skip);
        if (!vr_skip)
            vr_draw_now(0, vertex_count, first_vertex, 0);
        vr_haze_end();
        feedback_end(fb);
    }

    /* Restore previous VB binding if any */
    if (g_cur_vb) {
        D3D8VertexBuffer *vb = (D3D8VertexBuffer *)g_cur_vb;
        rhi_set_vertex_buffer(0, vb->buffer, g_cur_vb_stride, 0);
    }
    return S_OK;
}

static HRESULT __stdcall dev_DrawIndexedPrimitiveUP(IDirect3DDevice8 *self, D3DPRIMITIVETYPE PrimitiveType, UINT MinVertexIndex, UINT NumVertices, UINT PrimitiveCount, const void *pIndexData, D3DFORMAT IndexDataFormat, const void *pVertexData, UINT VertexStreamZeroStride)
{
    (void)self; (void)MinVertexIndex;
    g_d3d_draw_count++;
    uint32_t topology;
    UINT index_count, vb_size, ib_size;
    UINT vb_offset, ib_offset;
    UINT idx_bytes, first_index = 0;
    INT base_vertex = 0;

    if (!pVertexData || !pIndexData || !VertexStreamZeroStride) return E_INVALIDARG;

    topology = map_primitive_type(PrimitiveType, PrimitiveCount, &index_count);
    if (index_count == 0) return E_INVALIDARG;


    idx_bytes = (IndexDataFormat == D3DFMT_INDEX32) ? 4 : 2;
    vb_size = NumVertices * VertexStreamZeroStride;
    ib_size = index_count * idx_bytes;

    /* Append vertices and indices to their rings; the draw reads them at
     * the returned offsets. */
    vb_offset = up_ring_upload(&g_up_vertex_ring, pVertexData, vb_size,
                               up_stable_bind() ? VertexStreamZeroStride : 1);
    if (vb_offset == (UINT)-1) return E_OUTOFMEMORY;
    ib_offset = up_ring_upload(&g_up_index_ring, pIndexData, ib_size, idx_bytes);
    if (ib_offset == (UINT)-1) return E_OUTOFMEMORY;

    /* Bind, prepare, draw: the rings at 0, the draw starting at the data's
     * index and vertex (up_stable_bind), or each at its data's own offset. */
    if (up_stable_bind()) {
        first_index = ib_offset / idx_bytes;
        base_vertex = (INT)(vb_offset / VertexStreamZeroStride);
        vb_offset = ib_offset = 0;
    }
    rhi_set_vertex_buffer(0, g_up_vertex_ring.buffer, VertexStreamZeroStride, vb_offset);
    rhi_set_index_buffer(g_up_index_ring.buffer, idx_bytes * 8, ib_offset);

    /* Vertex shader: try programmable VS first, fall back to FVF fixed-function */
    d3d8_shaders_prepare_draw(g_device_state.vertex_shader);  /* VS, then the combiner PS or the fixed-function one */

    /* Where a screen-space draw goes in widescreen: squeezed to 4:3 with
     * the HUD, or spanning the picture like a backdrop or a fade. After
     * prepare_draw, which is what decides whether this is a screen-space
     * draw at all. */
    d3d8_place_2d_draw(pVertexData, VertexStreamZeroStride, NumVertices);
    d3d8_states_apply();

    rhi_set_topology(topology);
    g_late_v = pVertexData;
    g_late_stride = VertexStreamZeroStride;
    if (lights_before_draw(index_count)) {         /* its pass changed what was bound: bound again */
        d3d8_shaders_prepare_draw(g_device_state.vertex_shader);
        d3d8_place_2d_draw(pVertexData, VertexStreamZeroStride, NumVertices);
        d3d8_states_apply();
        rhi_set_topology(topology);
    }
    stage0_probe();
    {
        DWORD fb = feedback_begin();
        BOOL vr_skip = xbox_D3D8VrSkipDraw();
        vr_diag_draw(pVertexData, VertexStreamZeroStride, NumVertices, vr_skip);
        if (!vr_skip)
            vr_draw_now(1, index_count, first_index, (int32_t)base_vertex);
        vr_haze_end();
        feedback_end(fb);
    }

    /* Restore previous bindings */
    if (g_cur_vb) {
        D3D8VertexBuffer *vb = (D3D8VertexBuffer *)g_cur_vb;
        rhi_set_vertex_buffer(0, vb->buffer, g_cur_vb_stride, 0);
    }
    if (g_cur_ib) {
        D3D8IndexBuffer *ib = (D3D8IndexBuffer *)g_cur_ib;
        rhi_set_index_buffer(ib->buffer, ib->format == D3DFMT_INDEX32 ? 32 : 16, 0);
    }
    return S_OK;
}

static HRESULT __stdcall dev_CreateTexture(IDirect3DDevice8 *self, UINT Width, UINT Height, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DTexture8 **ppTexture)
{
    (void)self; (void)Pool;
    return d3d8_CreateTextureImpl(Width, Height, Levels, Usage, Format, ppTexture);
}

static HRESULT __stdcall dev_CreateImageSurface(IDirect3DDevice8 *self, UINT Width, UINT Height, D3DFORMAT Format, IDirect3DSurface8 **ppSurface)
{
    (void)self;
    return d3d8_CreateImageSurfaceImpl(Width, Height, Format, ppSurface);
}

static HRESULT __stdcall dev_CreateCubeTexture(IDirect3DDevice8 *self, UINT EdgeLength, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DCubeTexture8 **ppCubeTexture)
{
    (void)self; (void)Pool;
    return d3d8_CreateCubeTextureImpl(EdgeLength, Levels, Usage, Format, ppCubeTexture);
}

static HRESULT __stdcall dev_CreateVolumeTexture(IDirect3DDevice8 *self, UINT Width, UINT Height, UINT Depth, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DVolumeTexture8 **ppVolumeTexture)
{
    (void)self; (void)Pool;
    return d3d8_CreateVolumeTextureImpl(Width, Height, Depth, Levels, Usage, Format, ppVolumeTexture);
}

static HRESULT __stdcall dev_CreateVertexBuffer(IDirect3DDevice8 *self, UINT Length, DWORD Usage, DWORD FVF, D3DPOOL Pool, IDirect3DVertexBuffer8 **ppVertexBuffer)
{
    (void)self; (void)Pool;
    return d3d8_CreateVertexBufferImpl(Length, Usage, FVF, ppVertexBuffer);
}

static HRESULT __stdcall dev_CreateIndexBuffer(IDirect3DDevice8 *self, UINT Length, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DIndexBuffer8 **ppIndexBuffer)
{
    (void)self; (void)Pool;
    return d3d8_CreateIndexBufferImpl(Length, Usage, Format, ppIndexBuffer);
}

static HRESULT __stdcall dev_CreateRenderTarget(IDirect3DDevice8 *self, UINT Width, UINT Height, D3DFORMAT Format, D3DMULTISAMPLE_TYPE MultiSample, BOOL Lockable, IDirect3DSurface8 **ppSurface)
{
    (void)self; (void)Lockable;
    RhiImageDesc td;
    RhiImage *img;
    UINT sample_count;

    if (!ppSurface || !Width || !Height) return E_INVALIDARG;

    sample_count = d3d8_msaa_sample_count(MultiSample);
    if (sample_count > 1) {
        RhiFormat fmt = d3d8_to_dxgi_format(Format);
        /* Validate against the host's limits; fall back gracefully. */
        if (!rhi_sample_count_supported(fmt, sample_count)) {
            UINT counts[] = { 9, 8, 4, 2, 1 };
            UINT i;
            for (i = 0; i < 5; i++) {
                if (counts[i] >= sample_count) continue;
                if (rhi_sample_count_supported(fmt, counts[i])) {
                    sample_count = counts[i];
                    break;
                }
            }
            if (sample_count > 1) {
                fprintf(stderr, "D3D8: MSAA %lu unsupported, falling back to %lu samples\n",
                        d3d8_msaa_sample_count(MultiSample) > 1 ? (unsigned long)d3d8_msaa_sample_count(MultiSample) : 0,
                        (unsigned long)sample_count);
            } else {
                sample_count = 1;
            }
        }
    }

    memset(&td, 0, sizeof(td));
    td.type = RHI_IMAGE_2D;
    td.width = Width;
    td.height = Height;
    td.depth = 1;
    td.mip_levels = 1;
    td.format = d3d8_to_dxgi_format(Format);
    td.samples = sample_count;
    td.sample_quality = 0;
    td.usage = RHI_USAGE_DEFAULT;
    td.bind = RHI_BIND_RENDER_TARGET | RHI_BIND_SAMPLED;

    img = rhi_image_create(&td, NULL);
    if (!img) {
        fprintf(stderr, "D3D8: CreateRenderTarget failed (fmt=0x%X %ux%u)\n", Format, Width, Height);
        return E_FAIL;
    }

    *ppSurface = d3d8_surface_create(img, 0, 0, Width, Height, Format,
                                     D3DPOOL_DEFAULT, D3DUSAGE_RENDERTARGET,
                                     MultiSample, NULL, 0);
    rhi_image_destroy(img);
    return *ppSurface ? S_OK : E_OUTOFMEMORY;
}

static HRESULT __stdcall dev_CreateDepthStencilSurface(IDirect3DDevice8 *self, UINT Width, UINT Height, D3DFORMAT Format, D3DMULTISAMPLE_TYPE MultiSample, IDirect3DSurface8 **ppSurface)
{
    (void)self;
    RhiImageDesc td;
    RhiImage *img;
    RhiFormat host;
    D3DFORMAT surface_format = Format;
    UINT sample_count;

    if (!ppSurface || !Width || !Height) return E_INVALIDARG;

    host = d3d8_to_dxgi_format(Format);
    if (host == RHI_FORMAT_R16_FLOAT) {
        /* F16 has no host depth equivalent; fall back to D16. */
        fprintf(stderr, "D3D8: F16 depth surface falling back to D16\n");
        host = RHI_FORMAT_D16_UNORM;
        surface_format = D3DFMT_D16;
    }

    sample_count = d3d8_msaa_sample_count(MultiSample);
    if (sample_count > 1) {
        if (!rhi_sample_count_supported(host, sample_count)) {
            UINT counts[] = { 9, 8, 4, 2, 1 };
            UINT i;
            for (i = 0; i < 5; i++) {
                if (counts[i] >= sample_count) continue;
                if (rhi_sample_count_supported(host, counts[i])) {
                    sample_count = counts[i];
                    break;
                }
            }
            if (sample_count > 1)
                fprintf(stderr, "D3D8: depth MSAA %lu unsupported, fallback %lu samples\n",
                        (unsigned long)d3d8_msaa_sample_count(MultiSample),
                        (unsigned long)sample_count);
            else
                sample_count = 1;
        }
    }

    memset(&td, 0, sizeof(td));
    td.type = RHI_IMAGE_2D;
    td.width = Width;
    td.height = Height;
    td.depth = 1;
    td.mip_levels = 1;
    td.format = host;
    td.samples = sample_count;
    td.sample_quality = 0;
    td.usage = RHI_USAGE_DEFAULT;
    td.bind = RHI_BIND_DEPTH;

    img = rhi_image_create(&td, NULL);
    if (!img) {
        fprintf(stderr, "D3D8: CreateDepthStencilSurface failed (fmt=0x%X)\n", Format);
        return E_FAIL;
    }

    *ppSurface = d3d8_surface_create(img, 0, 0, Width, Height, surface_format,
                                     D3DPOOL_DEFAULT, D3DUSAGE_DEPTHSTENCIL,
                                     MultiSample, NULL, 0);
    rhi_image_destroy(img);
    return *ppSurface ? S_OK : E_OUTOFMEMORY;
}

/* D3D11 drops a shader resource view that aliases the render target being
 * bound, and never puts it back. That matters as soon as a title renders into
 * something it also samples -- an environment cube, rendered face by face
 * with the cube itself bound on a stage -- because the stage would read zero
 * for the rest of the frame. Every stage is re-applied around a target
 * switch: the one that aliases the new target is cleared deliberately, and
 * the others are restored.
 *
 * SetTexture is the only other place that binds these, so nothing else
 * reinstates them per draw. */
static void rebind_stage_srvs(RhiImage *target)
{
    DWORD stage;

    for (stage = 0; stage < MAX_TEXTURE_STAGES; stage++) {
        RhiView *srv = NULL;

        if (!g_cur_textures[stage])
            srv = empty_stage_view();
        else if (d3d8_base_resource(g_cur_textures[stage]) != target)
            srv = d3d8_base_srv(g_cur_textures[stage]);
        rhi_set_textures(stage, 1, &srv);
    }
}

/* A texture's sampled view changed under it (d3d8_screencopy.c's sharp
 * copies): bound to a stage now, it is bound again. */
void d3d8_texture_view_changed(IDirect3DBaseTexture8 *texture)
{
    DWORD stage;

    for (stage = 0; stage < 4; stage++)
        if (texture && g_cur_textures[stage] == texture) {
            RhiView *srv = d3d8_base_srv(texture);
            if (srv)
                rhi_set_textures(stage, 1, &srv);
        }
}

static HRESULT __stdcall dev_SetRenderTarget(IDirect3DDevice8 *self, IDirect3DSurface8 *pRenderTarget, IDirect3DSurface8 *pZStencilSurface)
{
    (void)self;
    RhiView *rtv;
    RhiView *dsv = NULL;
    D3D8Surface *rt = (D3D8Surface *)pRenderTarget;
    D3D8Surface *ds = (D3D8Surface *)pZStencilSurface;

    /* Refused before anything changes, so a bad call leaves the old targets
     * bound on both sides. NULL is the back buffer (not D3D8, which refuses
     * it); a NULL depth surface is no depth, as in D3D8 -- the device's own
     * is the surface GetDepthStencilSurface returns at creation. */
    if (rt && !rt->rtv) {
        /* Said with the surface's shape the first few times and then
         * counted: Outrun 2 hits this once a frame for a cube face, and a
         * line a frame on the swapping thread is a cost of its own. */
        static unsigned refused;
        refused++;
        if (refused <= 3 || (refused % 1000) == 0)
            fprintf(stderr, "D3D8: SetRenderTarget on non-renderable surface: "
                    "%ux%u format %d usage 0x%X subresource %u (%u time(s))\n",
                    rt->width, rt->height, (int)rt->format, (unsigned)rt->usage,
                    rt->subresource, refused);
        return E_INVALIDARG;
    }
    if (ds && !ds->dsv) {
        fprintf(stderr, "D3D8: SetRenderTarget with non-depth stencil surface\n");
        return E_INVALIDARG;
    }
    /* D3D11 ignores a binding whose depth is not the target's size, which
     * would leave draws going to the previous target. */
    if (ds && (ds->width  != (rt ? rt->width  : g_device_state.width) ||
               ds->height != (rt ? rt->height : g_device_state.height))) {
        fprintf(stderr, "D3D8: SetRenderTarget with depth %ux%u for a %ux%u target\n",
                ds->width, ds->height,
                rt ? rt->width : g_device_state.width,
                rt ? rt->height : g_device_state.height);
        return E_INVALIDARG;
    }
    if (rt != g_cur_rt || ds != g_cur_ds)
        d3d8_lights_flush("a change of target");   /* lights late: onto the scene first */
    if (rt) IDirect3DSurface8_AddRef(pRenderTarget);
    if (ds) IDirect3DSurface8_AddRef(pZStencilSurface);
    if (g_cur_rt) IDirect3DSurface8_Release(&g_cur_rt->iface);
    if (g_cur_ds) IDirect3DSurface8_Release(&g_cur_ds->iface);
    g_cur_rt = rt;
    g_cur_ds = ds;

    rtv = rt ? rt->rtv : g_device_state.rhi_default_rtv;
    dsv = ds ? ds->dsv : NULL;
    rhi_set_render_target(rtv, dsv);
    rebind_stage_srvs(rt ? rt->image : NULL);
    return S_OK;
}

static HRESULT __stdcall dev_GetRenderTarget(IDirect3DDevice8 *self, IDirect3DSurface8 **ppRenderTarget)
{
    (void)self;
    if (!ppRenderTarget) return E_INVALIDARG;
    if (g_cur_rt) {
        *ppRenderTarget = &g_cur_rt->iface;
        IDirect3DSurface8_AddRef(*ppRenderTarget);
    } else {
        *ppRenderTarget = NULL;
    }
    return S_OK;
}

static HRESULT __stdcall dev_GetDepthStencilSurface(IDirect3DDevice8 *self, IDirect3DSurface8 **ppZStencilSurface)
{
    (void)self;
    if (!ppZStencilSurface) return E_INVALIDARG;
    if (g_cur_ds) {
        *ppZStencilSurface = &g_cur_ds->iface;
        IDirect3DSurface8_AddRef(*ppZStencilSurface);
    } else {
        *ppZStencilSurface = NULL;
    }
    return S_OK;
}

/* The NV2A's screen-space offset, in guest pixels.
 *
 * The XDK adds 0.53125 to every screen position the hardware rasterises
 * (D3DDevice_SetScreenSpaceOffset stores the title's offset plus that
 * constant, 0x003C34D8 in Rainbow Six 3's 5659 build), which puts the
 * console's pixel centres on integer coordinates: the D3D8 rule titles write
 * their screen-space quads for, -0.5 to 639.5 over a 640-wide target. The
 * host puts them at +0.5, so everything was drawn half a pixel up and to the
 * left of where the console draws it. Alone that is a slight softening; in a
 * pass that reads the previous pass's pixels it accumulates. Rainbow Six 3's
 * bloom halves the picture eight times, and its glow came out 24 pixels above
 * the lights it belongs to, a ghost of the scene over every frame.
 *
 * Applied to the viewport, as the hardware applies it, so every draw moves:
 * pre-transformed, vertex programs and the fixed function alike. 0.5 rather
 * than 0.53125: the 1/32 is the hardware's rounding bias, and at 0.5 a
 * texel-for-pixel copy lands exactly. RECOMP_D3D8_PIXEL_OFFSET=<pixels>
 * overrides it (0 for the old placement). */
static float pixel_offset(void)
{
    static float offset = -1.0f;

    if (offset < 0.0f) {
        const char *e = getenv("RECOMP_D3D8_PIXEL_OFFSET");
        offset = e && *e ? (float)atof(e) : 0.5f;
        if (offset < 0.0f || offset > 1.0f)
            offset = 0.5f;
    }
    return offset;
}

static void apply_host_viewport(void)
{
    const D3DVIEWPORT8 *vp = &g_device_state.viewport;
    float sx = rt_scale_x(), sy = rt_scale_y();
    float k, cx;
    RhiViewport hv;

    if (!rhi_device_ready())
        return;

    hv.x         = ((FLOAT)vp->X + pixel_offset()) * sx;
    hv.y         = ((FLOAT)vp->Y + pixel_offset()) * sy;
    hv.width     = (FLOAT)vp->Width * sx;
    hv.height    = (FLOAT)vp->Height * sy;
    hv.min_depth = vp->MinZ;
    hv.max_depth = vp->MaxZ;

    /* In widescreen the whole scene is stretched horizontally at present,
     * which is right for geometry that went through a widened projection
     * and wrong for everything else. Squeezing the 2D viewport by the same
     * factor, about the middle of the scene, means the stretch puts it
     * back: a HUD laid out for 4:3 keeps its proportions and sits in the
     * centre. Nothing is resampled twice -- the squeeze is a viewport, so
     * the draw is simply rasterised narrower. The scissor follows it, in
     * d3d8_GetScissor. */
    if (two_d_squeeze(&k, &cx)) {
        hv.x = cx + (hv.x - cx) * k;
        hv.width *= k;
    }

    /* Hor+ for a title that can widen its field of view but not change its
     * aspect: its wider picture is taller by the same amount, so each 3D
     * viewport is drawn that much taller about the middle of the screen and
     * the rows that added fall off the top and bottom. Scaling the
     * rectangle rather than the projection keeps a title that draws through
     * several viewports in one frame (Max Payne, one for each portal)
     * joined up: every rectangle moves the way the picture inside it does.
     * A viewport may reach past its target; the rasteriser clips. */
    {
        float zoom, cy;

        if (three_d_vzoom(&zoom, &cy)) {
            hv.y = cy + (hv.y - cy) * zoom;
            hv.height *= zoom;
        }
    }

    rhi_set_viewports(1, &hv);
}

/* Called once per draw, from the shader path that knows which kind of
 * draw it is. Cheap when nothing changes, which is the common case: a
 * frame is a run of 3D draws and then a run of 2D ones. */
static void set_squeeze(BOOL on)
{
    if (!d3d8_display_wide_now())
        on = FALSE;
    if (g_2d_squeeze == (on ? TRUE : FALSE))
        return;
    g_2d_squeeze = on ? TRUE : FALSE;
    apply_host_viewport();
}

void d3d8_SetTwoDSqueeze(BOOL on)
{
    BOOL was = g_2d_screen_space;

    g_2d_screen_space = on ? TRUE : FALSE;
    /* The vertical zoom is for 3D draws only, so the viewport changes with
     * the kind of draw even where the squeeze does not. */
    if (was != g_2d_screen_space && g_3d_vzoom != 1.0f) {
        g_2d_squeeze = (on && d3d8_display_wide_now()) ? TRUE : FALSE;
        apply_host_viewport();
        return;
    }
    set_squeeze(on);
}

BOOL d3d8_GetTwoDSqueeze(void) { return g_2d_squeeze; }

/* The horizontal extent a screen-space draw can reach, in the title's own
 * screen pixels: its vertices, clipped by the scissor. FALSE when the
 * positions cannot be found.
 *
 * The vertices are the ones handed to the draw: everything reaches this
 * device as DrawPrimitiveUP, including the draws the title sourced from
 * a vertex buffer -- the HLE reads those itself and passes the bytes.
 * Position sits at the offset the program's own declaration gives for
 * the register it copies oPos from. */
/* Whether the last draw_extent measured a fixed-function draw. */
static BOOL g_extent_fixed_function;
/* Whether its vertices carry a position and nothing else: whatever the
 * stages hold, nothing varies across such a draw but where it is, so it is
 * flat colour. Gladius draws its fades and letterbox bars that way with the
 * last real texture still bound. */
static BOOL g_extent_position_only;

/* The title's own test for a screen-space draw (xbox_D3D8SetScreenSpaceTest),
 * and what it said of the draw in hand. */
static XboxD3D8ScreenSpaceTest g_title_2d_test;
static BOOL  g_title_2d_draw;
static float g_title_2d_lo, g_title_2d_hi;

void xbox_D3D8SetScreenSpaceTest(XboxD3D8ScreenSpaceTest test)
{
    g_title_2d_test = test;
}

static BOOL draw_extent(const void *vertices, UINT stride, UINT count,
                        float *lo_out, float *hi_out)
{
    const unsigned char *p = (const unsigned char *)vertices;
    UINT offset = 0, i;
    DWORD handle = g_device_state.vertex_shader;
    float lo = 3.4e38f, hi = -3.4e38f;
    float map_scale = 1.0f, map_offset = 0.0f;
    int mapped = 0;

    g_extent_fixed_function = FALSE;
    g_extent_position_only = FALSE;
    if (!p || !stride || !count)
        return FALSE;
    /* A draw the title's own test called screen-space: the extent is the
     * one that test worked out, since the vertices are not in pixels. */
    if (g_title_2d_draw) {
        lo = g_title_2d_lo;
        hi = g_title_2d_hi;
        g_extent_fixed_function = TRUE;
        if (g_scissor_enabled && !g_cur_rt) {
            if ((float)g_scissor.left > lo)  lo = (float)g_scissor.left;
            if ((float)g_scissor.right < hi) hi = (float)g_scissor.right;
        }
        *lo_out = lo;
        *hi_out = hi;
        return TRUE;
    }
    if (d3d8_vsh_is_programmable(handle)) {
        int reg = d3d8_vsh_bound_pos_input();

        if (reg < 0 || !d3d8_vsh_bound_input_offset(reg, &offset))
            return FALSE;
        mapped = d3d8_vsh_bound_pos_map(&map_scale, &map_offset);
        g_extent_position_only = offset == 0 && stride <= 3u * sizeof(float);
    } else if (d3d8_fvf_transformed(handle)) {
        /* Fixed function: the handle is the FVF, and a pre-transformed
         * vertex starts with its screen position. Asking the program
         * helpers instead answered for whichever program was bound last,
         * and usually not at all -- so a fixed-function backdrop never
         * escaped the squeeze: OutRun 2's menus came out as a 4:3 box with
         * the clear colour at the sides once its user-pointer 2D was
         * squeezed (49da008). */
        offset = 0;
        g_extent_fixed_function = TRUE;
    } else {
        return FALSE;
    }
    if (offset + sizeof(float) > stride)
        return FALSE;

    /* Every vertex, not a sample of them. A backdrop is not always a
     * quad -- this title builds several out of long strips -- and
     * measuring only the first few of those reported an extent that
     * stopped short of the edge, so the draw was squeezed and the seam
     * it was supposed to remove stayed. The bound is a sanity limit, not
     * a sample: screen-space draws are small, and this runs only for
     * them. */
    if (count > 8192)
        count = 8192;

    for (i = 0; i < count; i++) {
        float x;

        memcpy(&x, p + (size_t)i * stride + offset, sizeof x);
        if (x < lo) lo = x;
        if (x > hi) hi = x;
    }

    /* A program that maps its positions itself (oPos = v * c[a] + c[b]):
     * its pixels, then the guest's, through the same screen-space undo the
     * host program applies -- the mapping is in the render target's own
     * pixels, which for a multisampled screen are not the guest's. Without
     * this Gladius's -1..1 quads measured two pixels wide, so its fades and
     * letterbox bars never escaped the squeeze and covered only the middle
     * of a widescreen picture. */
    if (mapped) {
        float sc[4], so[4], a, b;
        int ss_on = 0;
        UINT gw = d3d8_GetGuestWidth();

        a = lo * map_scale + map_offset;
        b = hi * map_scale + map_offset;
        d3d8_vsh_get_screenspace(sc, so, &ss_on);
        if (ss_on && sc[0] != 0.0f && gw) {
            a = ((a - so[0]) / sc[0] + 1.0f) * 0.5f * (float)gw;
            b = ((b - so[0]) / sc[0] + 1.0f) * 0.5f * (float)gw;
        }
        lo = a < b ? a : b;
        hi = a < b ? b : a;
    }

    /* What the draw can reach, not what it is: a quad the size of the
     * screen under a scissor the size of a menu box is that box's
     * background. TimeSplitters 2 fills its difficulty list that way, and
     * measured unclipped it passed for a backdrop, stayed unsqueezed, and
     * showed as a dark panel beside the squeezed list. Both are in the
     * title's own screen pixels. */
    if (g_scissor_enabled && !g_cur_rt) {
        if ((float)g_scissor.left > lo)  lo = (float)g_scissor.left;
        if ((float)g_scissor.right < hi) hi = (float)g_scissor.right;
    }

    *lo_out = lo;
    *hi_out = hi;
    return TRUE;
}

/* Whether the bound textures make a draw a pass over the whole screen
 * rather than a picture placed on it: stage 0 is nothing or a few texels
 * (flat colour), or some stage holds a copy of the frame.
 *
 * Only stage 0 is asked about pictures. A title leaves textures bound on
 * stages its shader never reads, so a later stage holding something
 * large says nothing; TimeSplitters 2's glow passes, for one, have the
 * frame on stage 0 and a 1x1 white texture on stage 1. */
/* Whether stage 0 holds a frame the title rendered itself (scene_sized):
 * a picture of the screen, which spans it. Gladius crossfades between two
 * such snapshots at its scene changes, and squeezed, the outgoing scene
 * shrank into the middle of the incoming one. */
static BOOL draw_samples_scene(void)
{
    IDirect3DBaseTexture8 *tex = d3d8_GetStageTexture(0);
    UINT w = 0, h = 0;

    return tex && IDirect3DBaseTexture8_GetType(tex) == D3DRTYPE_TEXTURE &&
           (((D3D8Texture *)tex)->usage & D3DUSAGE_RENDERTARGET) &&
           d3d8_base_size(tex, &w, &h) && scene_sized(w, h);
}

static BOOL draw_is_screen_pass(void)
{
    IDirect3DBaseTexture8 *tex;
    UINT w = 0, h = 0;
    DWORD s;

    for (s = 0; s < 4; s++) {
        tex = d3d8_GetStageTexture(s);
        if (tex && IDirect3DBaseTexture8_GetType(tex) == D3DRTYPE_TEXTURE &&
            ((D3D8Texture *)tex)->screen_copy)
            return TRUE;
    }
    tex = d3d8_GetStageTexture(0);
    if (!tex)
        return TRUE;
    /* A frame the title rendered itself, the screen's size: a picture of the
     * screen, which spans it. Gladius crossfades between two such snapshots
     * at its scene changes, and squeezed, the outgoing scene shrank into
     * the middle of the incoming one. */
    if (draw_samples_scene())
        return TRUE;
    /* Up to 4x4: Gladius keeps a 4x4 white texture bound for its
     * untextured quads, its fades and cutscene letterbox bars among them,
     * and at 1x1 they stayed in the centred 4:3 box. */
    return d3d8_base_size(tex, &w, &h) && w <= 4 && h <= 4;
}

/* Does this draw cover the guest's full width, and so escape the 2D
 * squeeze?
 *
 * A screen-space draw that spans the screen is a backdrop, a fade, a
 * letterbox bar or a video frame, and squeezing it leaves the sides of a
 * widescreen picture showing whatever was behind. One that does not is a
 * HUD element, which belongs in the centred box. The difference is the
 * draw's own extent (draw_extent), so measure it rather than keep a list
 * of elements -- unless the title keeps the list (xbox_D3D8SetTwoDPlacement).
 *
 * When the extent is unavailable the answer is FALSE, which keeps the
 * squeeze. That is the safe way to be wrong: a squeezed backdrop is
 * visibly odd in one place, a stretched HUD is subtly wrong everywhere.
 */
BOOL d3d8_draw_escapes_squeeze(const void *vertices, UINT stride, UINT count)
{
    UINT guest_w = d3d8_GetGuestWidth();
    float lo, hi;

    if (!guest_w || !draw_extent(vertices, stride, count, &lo, &hi))
        return FALSE;

    /* How much of the width the draw covers, in the title's own screen
     * pixels. Coverage rather than "touches both edges": this title
     * builds its backdrop from overlapping strips, and the ones that run
     * off the left edge stop a little short of the right. Measured on a
     * menu the pieces fall into two groups with a gap between them:
     * backdrop from 77% of the width upwards, and everything smaller at
     * 70% and below. The threshold sits in that gap.
     *
     * It was 85% first, which split the backdrop rather than separating
     * it from the HUD: the widest strips passed and the rest did not, so
     * the tiling came apart and left an edge partway across where one
     * stopped and the squeezed next one began. A backdrop only looks
     * right if all of it is treated the same way.
     *
     * 75% is a measurement of one title's menu, not a principle, and the
     * gap it sits in is about six points wide. Another title may not
     * leave one.
     *
     * With centre_2d that measurement is not trusted at all. The same
     * title's menus still came apart at it: a glow drawn over the right
     * third of the screen was squeezed off the hex backdrop it was painted
     * to meet, leaving an edge, and a header that animates across the
     * threshold flickered between the two treatments. So there only a
     * whole-screen pass escapes: one covering the full width that is flat
     * colour -- a fade, a tint, a letterbox bar -- or that draws the frame
     * itself back over the frame, which squeezed would put a shrunken copy
     * of the picture in the middle of it. */
    if (d3d8_display_policy()->centre_2d)
        return ((hi - lo) >= (float)guest_w * 0.98f &&
                (draw_is_screen_pass() || g_extent_position_only))
               ? TRUE : FALSE;
    /* A fixed-function draw escapes only if it covers the whole width. The
     * 75% gap above was measured on program draws; OutRun 2 batches HUD
     * pieces into fixed-function draws, and one holding part of the score
     * spans more than 75% -- at that threshold it escaped and split the
     * score's digits across the screen. Its menu backdrop covers it all. */
    /* The title's rendered frame drawn back to the screen is the frame,
     * whoever draws it: Pro Evolution Soccer 5 composites its match with a
     * pre-transformed quad inset 9 pixels each side (97% of the width),
     * and squeezed, the whole match sat in a 4:3 box. */
    if ((hi - lo) >= (float)guest_w * 0.9f && draw_samples_scene())
        return TRUE;
    if (g_extent_fixed_function)
        return ((hi - lo) >= (float)guest_w * 0.98f) ? TRUE : FALSE;
    return ((hi - lo) >= (float)guest_w * 0.75f) ? TRUE : FALSE;
}

/* RECOMP_D3D8_2D_TAGS=1: every 120 frames, each placement tag the title
 * set, with its screen-space draws and the extent they reached (clipped by
 * the scissor, in the title's pixels). This is how a title project builds
 * its placement table: it tags draws with the code that made them, and
 * this says what each tag actually drew. */
typedef struct TwoDTagStat {
    uint32_t      tag;
    int           placement;
    unsigned long draws;
    float         lo, hi;       /* everything the tag drew in the window */
    float         widest;       /* its widest single draw */
    float         ylo, yhi;     /* and down it, unclipped (the vertices' own) */
    float         zlo, zhi;     /* its depths, as the vertices give them */
    unsigned long kinds[6];     /* in VR, drawn: on the HUD's plane, in the world by its own
                                 * depth, as a glow, as a haze, with a gun, left flat */
} TwoDTagStat;

static TwoDTagStat   g_tag_stats[256];
static int           g_tag_count;
static int           g_tag_log = -1;
static unsigned long g_tag_frames;
static int           g_tag_last = -1;   /* the stat of the screen-space draw in hand */

static int two_d_tag_log(void)
{
    if (g_tag_log < 0) {
        const char *v = getenv("RECOMP_D3D8_2D_TAGS");
        g_tag_log = v && *v && strcmp(v, "0") != 0;
    }
    return g_tag_log;
}

static void two_d_tag_note(const void *vertices, UINT stride, UINT count)
{
    TwoDTagStat *t = NULL;
    float lo, hi;
    int i;

    for (i = 0; i < g_tag_count; i++)
        if (g_tag_stats[i].tag == g_2d_tag && g_tag_stats[i].placement == g_2d_placement) {
            t = &g_tag_stats[i];
            break;
        }
    g_tag_last = -1;
    if (!t) {
        if (g_tag_count == (int)(sizeof g_tag_stats / sizeof g_tag_stats[0]))
            return;
        t = &g_tag_stats[g_tag_count++];
        memset(t, 0, sizeof *t);
        t->tag = g_2d_tag;
        t->placement = g_2d_placement;
        t->lo = t->ylo = t->zlo = 3.4e38f;
        t->hi = t->yhi = t->zhi = -3.4e38f;
    }
    g_tag_last = (int)(t - g_tag_stats);
    t->draws++;
    {
        float plo[4], phi[4];
        int n = 0;
        if (vr_diag_positions(vertices, stride, count, plo, phi, &n) && n >= 2) {
            if (plo[1] < t->ylo) t->ylo = plo[1];
            if (phi[1] > t->yhi) t->yhi = phi[1];
            if (n >= 3) {
                if (plo[2] < t->zlo) t->zlo = plo[2];
                if (phi[2] > t->zhi) t->zhi = phi[2];
            }
        }
    }
    if (draw_extent(vertices, stride, count, &lo, &hi)) {
        if (lo < t->lo) t->lo = lo;
        if (hi > t->hi) t->hi = hi;
        if (hi - lo > t->widest) t->widest = hi - lo;
    }
}

static void two_d_tag_frame(void)
{
    static const char *names[] = { "auto", "stretch", "centre", "left", "right", "side", "edge", "hidden", "glow",
                                   "gun-l", "gun-r", "wrist-a", "wrist-b" };
    UINT guest_w = d3d8_GetGuestWidth();
    int i;

    if (g_tag_log <= 0 || ++g_tag_frames % 120 != 0)
        return;
    fprintf(stderr, "[2D-TAGS] frame %lu: %d tag(s)\n", g_tag_frames, g_tag_count);
    for (i = 0; i < g_tag_count; i++) {
        const TwoDTagStat *t = &g_tag_stats[i];
        int pl = t->placement >= 0 && t->placement <= XBOX_D3D8_2D_WRIST_B ? t->placement : 0;

        if (!t->draws)
            continue;
        fprintf(stderr, "[2D-TAGS]   tag %08X %-7s draws %6lu  x %7.1f..%7.1f (%5.1f%%) "
                "widest %5.1f%%  y %7.1f..%7.1f  z %.6g..%.6g  vr hud %lu world %lu glow %lu "
                "haze %lu gun %lu flat %lu\n", t->tag, names[pl], t->draws, t->lo, t->hi,
                t->hi >= t->lo && guest_w ? (t->hi - t->lo) * 100.0f / (float)guest_w : 0.0f,
                guest_w ? t->widest * 100.0f / (float)guest_w : 0.0f, t->ylo, t->yhi,
                (double)t->zlo, (double)t->zhi, t->kinds[0], t->kinds[1], t->kinds[2],
                t->kinds[3], t->kinds[4], t->kinds[5]);
    }
    fflush(stderr);
    g_tag_count = 0;
}

void xbox_D3D8SetTwoDPlacement(int placement, uint32_t tag)
{
    int anchor;

    if (placement < XBOX_D3D8_2D_AUTO || placement > XBOX_D3D8_2D_WRIST_B)
        placement = XBOX_D3D8_2D_AUTO;
    g_2d_tag = tag;
    if (placement == g_2d_placement)
        return;
    g_2d_placement = placement;
    anchor = placement == XBOX_D3D8_2D_LEFT || placement == XBOX_D3D8_2D_RIGHT
             ? placement : XBOX_D3D8_2D_CENTRE;
    if (anchor == g_2d_anchor)
        return;
    g_2d_anchor = anchor;
    /* The anchor moved: a squeezed viewport already in place has to follow.
     * The scissor is recomputed at the next draw's state apply. */
    if (g_2d_squeeze)
        apply_host_viewport();
}

/* SIDE: the edge this draw is nearer, from where it sits in the title's
 * own pixels (clipped by the scissor). Thirds rather than halves, so that
 * a piece spanning the middle -- a message, a centred counter -- stays in
 * the middle. */
static int two_d_side_anchor(const void *vertices, UINT stride, UINT count)
{
    UINT guest_w = d3d8_GetGuestWidth();
    float lo, hi, mid;

    if (!guest_w || !draw_extent(vertices, stride, count, &lo, &hi))
        return XBOX_D3D8_2D_CENTRE;
    mid = (lo + hi) * 0.5f;
    if (mid < (float)guest_w / 3.0f)
        return XBOX_D3D8_2D_LEFT;
    if (mid > (float)guest_w * 2.0f / 3.0f)
        return XBOX_D3D8_2D_RIGHT;
    return XBOX_D3D8_2D_CENTRE;
}

int xbox_D3D8GetTwoDPlacement(uint32_t *tag)
{
    if (tag)
        *tag = g_2d_tag;
    return g_2d_placement;
}

/* Once per screen-space draw, after the shader path has said it is one:
 * where it goes in widescreen. The title's placement when it gave one,
 * otherwise the renderer's judgement from the draw's extent. */
void d3d8_place_2d_draw(const void *vertices, UINT stride, UINT count)
{
    /* Stereo: whether this screen-space draw reaches absurdly far off the
     * screen (xbox_D3D8VrSkipDraw). */
    g_vr_2d_depth_ok = FALSE;
    g_vr_2d_wild = g_2d_screen_space && g_vr_layers && xbox_vr_eyes_now() &&
                   vr_2d_wild(vertices, stride, count);
    /* RECOMP_VR_MENU_PROBE=<site hex> (research): every 120th frame, each
     * draw of that site's 2D, its extent and its first vertex's words, to
     * see how a menu marks the row it has picked. */
    {
        static int probe_read;
        static uint32_t probe;
        if (!probe_read) {
            const char *v = getenv("RECOMP_VR_MENU_PROBE");
            probe_read = 1;
            probe = v ? (uint32_t)strtoul(v, NULL, 16) : 0u;
        }
        if (probe && g_2d_tag == probe && g_tag_frames % 120 == 119) {
            float lo[4], hi[4];
            int n = 0, k;
            const uint32_t *w = (const uint32_t *)vertices;
            if (vr_diag_positions(vertices, stride, count, lo, hi, &n) && n >= 2) {
                fprintf(stderr, "[VR-PROBE] %08X frame %lu: %u vertices x %.1f..%.1f y %.1f..%.1f "
                        "stride %u ps %08lX tf %08lX:", probe, g_tag_frames, count, lo[0], hi[0],
                        lo[1], hi[1], stride, (unsigned long)g_device_state.pixel_shader,
                        (unsigned long)g_device_state.render_states[D3DRS_TEXTUREFACTOR]);
                for (k = 0; w && k < (int)(stride / 4u) && k < 10; k++)
                    fprintf(stderr, " %08X", w[k]);
                fprintf(stderr, "\n");
            }
        }
    }
    /* The menu pointer's highlight and items (xbox_vr_set_menu_tags). */
    if (g_2d_screen_space && g_2d_tag) {
        int which = g_2d_tag == vr_core_menu_tag(0) ? 0 : g_2d_tag == vr_core_menu_tag(1) ? 1 : -1;
        float lo[4], hi[4];
        int n = 0;
        if (which >= 0 && vr_diag_positions(vertices, stride, count, lo, hi, &n) && n >= 2)
            vr_core_menu_note(which, lo[0], lo[1], hi[0], hi[1]);
    }
    g_vr_glow_c_ok = FALSE;
    if (g_2d_screen_space && g_vr_layers && g_2d_placement == XBOX_D3D8_2D_GLOW) {
        float lo[4], hi[4];
        int n = 0;
        if (vr_diag_positions(vertices, stride, count, lo, hi, &n) && n >= 2) {
            g_vr_glow_c[0] = (lo[0] + hi[0]) * 0.5f;
            g_vr_glow_c[1] = (lo[1] + hi[1]) * 0.5f;
            g_vr_glow_c_ok = TRUE;
        }
    }
    static int glow_probe = -1;
    if (glow_probe < 0)
        glow_probe = getenv("RECOMP_VR_GLOW_PROBE") != NULL;
    if (glow_probe && g_2d_screen_space && g_2d_placement == XBOX_D3D8_2D_GLOW) {
        /* Research (glows off their lamps in the headset): how a glow's
         * pixels become its clip position -- the program's screen-space
         * transform and position map -- with its first vertex as handed. */
        static unsigned long n_glow;
        if (n_glow++ % 120 == 0) {
            float sc[4] = { 0 }, of[4] = { 0 }, s = 1.0f, o = 0.0f, v[4] = { 0 };
            int en = 0, prog = d3d8_vsh_is_programmable(g_device_state.vertex_shader), mapped = 0;
            UINT off = 0;
            d3d8_vsh_get_screenspace(sc, of, &en);
            if (prog) {
                int reg = d3d8_vsh_bound_pos_input();
                mapped = d3d8_vsh_bound_pos_map(&s, &o);
                if (reg >= 0)
                    d3d8_vsh_bound_input_offset(reg, &off);
            }
            if (vertices && off + 16 <= stride)
                memcpy(v, (const char *)vertices + off, sizeof v);
            fprintf(stderr, "[VR] glow probe: program %d (handle %08lX), screenspace %d scale %.3f %.3f "
                    "%.6g %.3f offset %.3f %.3f %.6g %.3f, position map %d (%.4f, %.4f), viewport %lu %lu "
                    "%lu %lu, first vertex %.2f %.2f %.6g %.6g (stride %u, %u vertices)\n",
                    prog, (unsigned long)g_device_state.vertex_shader, en, (double)sc[0], (double)sc[1],
                    (double)sc[2], (double)sc[3], (double)of[0], (double)of[1], (double)of[2],
                    (double)of[3], mapped, (double)s, (double)o,
                    (unsigned long)g_device_state.viewport.X, (unsigned long)g_device_state.viewport.Y,
                    (unsigned long)g_device_state.viewport.Width, (unsigned long)g_device_state.viewport.Height,
                    (double)v[0], (double)v[1], (double)v[2], (double)v[3], stride, count);
        }
    }
    /* A fixed-function draw through the title's projection is 3D to the
     * shader path. The title may know better: Max Payne draws its HUD, its
     * menus and its graphic novel as quads at one depth under the camera
     * that draws the world. */
    g_title_2d_draw = FALSE;
    if (!g_2d_screen_space && g_title_2d_test && vertices && stride && count &&
        !d3d8_vsh_is_programmable(g_device_state.vertex_shader)) {
        float lo = 0.0f, hi = 0.0f;

        if (g_title_2d_test(g_device_state.vertex_shader, vertices, stride, count,
                            (const float *)&g_device_state.transforms[D3DTS_WORLD],
                            (const float *)&g_device_state.transforms[D3DTS_VIEW],
                            (const float *)&g_device_state.transforms[D3DTS_PROJECTION],
                            &lo, &hi)) {
            g_title_2d_draw = TRUE;
            g_title_2d_lo = lo;
            g_title_2d_hi = hi;
            d3d8_SetTwoDSqueeze(TRUE);
        }
    }
    if (!g_2d_screen_space) {
        /* In perspective, onto the screen: xbox_D3D8SetWideFramesAuto. */
        if (!g_cur_rt)
            d3d8_display_note_3d_draw();
        return;
    }
    if (two_d_tag_log())
        two_d_tag_note(vertices, stride, count);
    if (!g_2d_squeeze)
        return;
    switch (g_2d_placement) {
    case XBOX_D3D8_2D_STRETCH:
    case XBOX_D3D8_2D_GLOW:
        set_squeeze(FALSE);
        break;
    case XBOX_D3D8_2D_CENTRE:
    case XBOX_D3D8_2D_LEFT:
    case XBOX_D3D8_2D_RIGHT:
    case XBOX_D3D8_2D_GUN_LEFT:
    case XBOX_D3D8_2D_GUN_RIGHT:
    case XBOX_D3D8_2D_WRIST_A:
    case XBOX_D3D8_2D_WRIST_B:
        break;
    case XBOX_D3D8_2D_SIDE: {
        int anchor = two_d_side_anchor(vertices, stride, count);

        if (anchor != g_2d_anchor) {
            g_2d_anchor = anchor;
            apply_host_viewport();
        }
        break;
    }
    case XBOX_D3D8_2D_EDGE: {
        /* Touching counts as reaching: a quad past the edge measures as
         * touching it under a scissor the size of the screen. */
        UINT guest_w = d3d8_GetGuestWidth();
        float lo, hi;

        if ((guest_w && draw_extent(vertices, stride, count, &lo, &hi) &&
             (lo <= 0.5f || hi >= (float)guest_w - 0.5f)) ||
            d3d8_draw_escapes_squeeze(vertices, stride, count))
            set_squeeze(FALSE);
        break;
    }
    default:
        if (d3d8_draw_escapes_squeeze(vertices, stride, count))
            set_squeeze(FALSE);
        break;
    }
}

static HRESULT __stdcall dev_SetViewport(IDirect3DDevice8 *self, const D3DVIEWPORT8 *pViewport)
{
    (void)self;
    if (pViewport) {
        g_device_state.viewport = *pViewport;
        apply_host_viewport();
    }
    return S_OK;
}

static HRESULT __stdcall dev_GetViewport(IDirect3DDevice8 *self, D3DVIEWPORT8 *pViewport)
{
    (void)self;
    if (pViewport) *pViewport = g_device_state.viewport;
    return S_OK;
}

static HRESULT __stdcall dev_SetMaterial(IDirect3DDevice8 *self, const D3DMATERIAL8 *pMaterial)
{
    (void)self;
    if (pMaterial) g_device_state.material = *pMaterial;
    return S_OK;
}

static HRESULT __stdcall dev_GetMaterial(IDirect3DDevice8 *self, D3DMATERIAL8 *pMaterial)
{
    (void)self;
    if (pMaterial) *pMaterial = g_device_state.material;
    return S_OK;
}

static HRESULT __stdcall dev_SetLight(IDirect3DDevice8 *self, DWORD Index, const D3DLIGHT8 *pLight)
{
    (void)self;
    if (Index < MAX_LIGHTS && pLight) g_device_state.lights[Index] = *pLight;
    return S_OK;
}

static HRESULT __stdcall dev_GetLight(IDirect3DDevice8 *self, DWORD Index, D3DLIGHT8 *pLight)
{
    (void)self;
    if (Index < MAX_LIGHTS && pLight) *pLight = g_device_state.lights[Index];
    return S_OK;
}

static HRESULT __stdcall dev_LightEnable(IDirect3DDevice8 *self, DWORD Index, BOOL Enable)
{
    (void)self;
    if (Index < MAX_LIGHTS) g_device_state.light_enable[Index] = Enable;
    return S_OK;
}

static HRESULT __stdcall dev_CreateVertexShader(IDirect3DDevice8 *self, const DWORD *pDeclaration, const DWORD *pFunction, DWORD *pHandle, DWORD Usage)
{
    (void)self; (void)pDeclaration; (void)Usage;
    if (!pHandle) return E_INVALIDARG;
    if (!pFunction) return E_INVALIDARG;
    /* Count instructions: each is 4 DWORDs, last has bit 0 of word[3] set (END flag) */
    {
        int i, num_insns = 0;
        for (i = 0; i < 136; i++) {
            num_insns++;
            if (pFunction[i * 4 + 3] & 1) break;  /* END bit in last word */
        }
        return d3d8_vsh_create_shader(pFunction, num_insns, pHandle);
    }
}

static HRESULT __stdcall dev_SetVertexShader(IDirect3DDevice8 *self, DWORD Handle)
{
    (void)self;
    g_device_state.vertex_shader = Handle;
    return S_OK;
}

static HRESULT __stdcall dev_GetVertexShader(IDirect3DDevice8 *self, DWORD *pHandle)
{
    (void)self;
    if (pHandle) *pHandle = g_device_state.vertex_shader;
    return S_OK;
}

static HRESULT __stdcall dev_SetVertexShaderConstant(IDirect3DDevice8 *self, INT Register, const void *pConstantData, DWORD ConstantCount)
{
    (void)self;
    d3d8_vsh_set_constant(Register, pConstantData, ConstantCount);
    return S_OK;
}

static HRESULT __stdcall dev_SetPixelShader(IDirect3DDevice8 *self, DWORD Handle)
{
    (void)self;
    g_device_state.pixel_shader = Handle;
    d3d8_combiners_set_pixel_shader(Handle);
    return S_OK;
}

static HRESULT __stdcall dev_GetPixelShader(IDirect3DDevice8 *self, DWORD *pHandle)
{
    (void)self;
    if (pHandle) *pHandle = g_device_state.pixel_shader;
    return S_OK;
}

static HRESULT __stdcall dev_SetPixelShaderConstant(IDirect3DDevice8 *self, INT Register, const void *pConstantData, DWORD ConstantCount)
{
    (void)self; (void)Register; (void)pConstantData; (void)ConstantCount;
    return S_OK;
}

static void __stdcall dev_SetGammaRamp(IDirect3DDevice8 *self, DWORD Flags, const D3DGAMMARAMP *pRamp)
{
    (void)self; (void)Flags; (void)pRamp;
}

static void __stdcall dev_GetGammaRamp(IDirect3DDevice8 *self, D3DGAMMARAMP *pRamp)
{
    (void)self; (void)pRamp;
}

static HRESULT __stdcall dev_SetPalette(IDirect3DDevice8 *self, DWORD PaletteNumber, const void *pEntries)
{
    (void)self;
    if (PaletteNumber >= D3D8_MAX_PALETTES) return E_INVALIDARG;
    d3d8_SetPalette(PaletteNumber, (const DWORD *)pEntries);

    /* A P8 texture bound to this stage bakes the palette at upload; re-bake
     * the raw indices so animated / colorized palettes take effect. */
    if (PaletteNumber < 4) {
        IDirect3DBaseTexture8 *tex = d3d8_GetStageTexture(PaletteNumber);
        if (tex) d3d8_refresh_palette(tex);
    }
    return S_OK;
}

static HRESULT __stdcall dev_BeginPush(IDirect3DDevice8 *self, DWORD Count, DWORD **ppPush)
{
    (void)self; (void)Count; (void)ppPush;
    /* TODO: Xbox push buffer emulation */
    return E_NOTIMPL;
}

static HRESULT __stdcall dev_EndPush(IDirect3DDevice8 *self, DWORD *pPush)
{
    (void)self; (void)pPush;
    return E_NOTIMPL;
}

/* DXGI sync interval for Swap. 1 waits for vertical blank, which is right
 * when this device is the title's display. A device run beside the title's
 * own D3D8 (hle_d3d8.c shadow mode) must not block: the title paces its
 * loader on frames presented, so a vsync wait here throttled Burnout 2 from
 * about 136 frames a second to 27 and cut how far a run got by two thirds. */
static UINT g_present_interval = 1;

void xbox_D3D8SetPresentInterval(UINT interval)
{
    g_present_interval = interval;
}

static HRESULT __stdcall dev_Swap(IDirect3DDevice8 *self, DWORD Flags)
{
    (void)self; (void)Flags;

    /* Pump Windows messages (same as dev_Present) */
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            ExitProcess(0);
        }
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    present_resolve();
    vr_draw_menu_preview();             /* RECOMP_VR_MENU_PREVIEW: the VR menu as BMPs, once */
    return (HRESULT)rhi_present(g_present_interval);
}

/* ================================================================
 * Frame interpolation's target (src/hle/hle_d3d8_interp.c)
 *
 * An in-between frame is drawn while the title's finished frame waits for
 * its vblank, so it cannot go to the scene target: that still holds the
 * frame about to be shown. Between Begin and End, "the back buffer" to
 * everything here -- SetRenderTarget(NULL), a screen copy, the resolve --
 * is a second image of the same size. The device depth buffer is shared:
 * the title's frame is finished with it, and the in-between frame starts
 * with the same clears that frame did.
 * ================================================================ */

static RhiImage *g_interp_image;
static RhiView  *g_interp_rtv, *g_interp_srv;
static UINT      g_interp_w, g_interp_h;
static BOOL      g_interp_on;

static void interp_target_destroy(void)
{
    rhi_view_destroy(g_interp_srv); g_interp_srv = NULL;
    rhi_view_destroy(g_interp_rtv); g_interp_rtv = NULL;
    rhi_image_destroy(g_interp_image); g_interp_image = NULL;
}

/* Trade the scene target for the other image, and rebind it if the back
 * buffer is what is bound. */
static void interp_target_swap(void)
{
    D3D8DeviceState *s = &g_device_state;
    RhiImage *image = s->rhi_scene_image;
    RhiView *rtv = s->rhi_default_rtv, *srv = s->rhi_scene_srv;

    s->rhi_scene_image = g_interp_image;
    s->rhi_default_rtv = g_interp_rtv;
    s->rhi_scene_srv = g_interp_srv;
    g_interp_image = image;
    g_interp_rtv = rtv;
    g_interp_srv = srv;
    if (!g_cur_rt)
        rhi_set_render_target(s->rhi_default_rtv, g_cur_ds ? g_cur_ds->dsv : NULL);
}

BOOL xbox_D3D8InterpBegin(void)
{
    D3D8DeviceState *s = &g_device_state;

    if (g_interp_on || !rhi_device_ready() || !s->rhi_scene_image)
        return FALSE;
    if (g_interp_image && (g_interp_w != s->width || g_interp_h != s->height))
        interp_target_destroy();
    if (!g_interp_image) {
        RhiImageDesc sd;

        memset(&sd, 0, sizeof sd);
        sd.type = RHI_IMAGE_2D;
        sd.width = s->width;
        sd.height = s->height;
        sd.depth = 1;
        sd.mip_levels = 1;
        sd.format = RHI_FORMAT_R8G8B8A8_UNORM;
        sd.samples = 1;
        sd.usage = RHI_USAGE_DEFAULT;
        sd.bind = RHI_BIND_RENDER_TARGET | RHI_BIND_SAMPLED;
        g_interp_image = rhi_image_create(&sd, NULL);
        if (g_interp_image)
            g_interp_rtv = rhi_view_create(g_interp_image, RHI_VIEW_RENDER_TARGET, NULL);
        if (g_interp_rtv)
            g_interp_srv = rhi_view_create(g_interp_image, RHI_VIEW_SAMPLED, NULL);
        if (!g_interp_srv) {
            interp_target_destroy();
            return FALSE;
        }
        g_interp_w = s->width;
        g_interp_h = s->height;
    }
    /* Lights late: the title's frame is still its own scene's until the
     * swap below, and its present (which would draw a queued pass) comes
     * after this in-between frame. */
    d3d8_lights_flush("frame interpolation");
    interp_target_swap();
    g_interp_on = TRUE;
    return TRUE;
}

/* The resolve and the present, without counting a frame: the title drew
 * none. */
void xbox_D3D8InterpPresent(void)
{
    if (!g_interp_on)
        return;
    follow_vrr();
    present_scene();
    rhi_present(g_present_interval);
}

void xbox_D3D8Represent(void)
{
    if (!rhi_device_ready())
        return;
    d3d8_lights_flush("a held redraw");   /* lights late: before its present, which this is */
    present_scene();
    rhi_present(g_present_interval);
}

void xbox_D3D8InterpEnd(void)
{
    if (!g_interp_on)
        return;
    interp_target_swap();
    g_interp_on = FALSE;
}

/* ================================================================
 * VR (src/vr): the frame drawn again for each eye and for the HUD
 *
 * Each slot is a target the scene's size, swapped in for the scene target
 * the way frame interpolation's is (interp_target_swap), so everything that
 * means "the back buffer" -- SetRenderTarget(NULL), screen copies, the
 * resolve -- means the slot's image while it is in. The depth buffer is
 * the device's: each replay starts with the title's own clears.
 * ================================================================ */

static struct { RhiImage *img; RhiView *rtv, *srv; UINT w, h; } g_vr_t[XBOX_D3D8_VR_SLOTS];
static int g_vr_slot = -1;

static void vr_slot_swap(int slot)
{
    D3D8DeviceState *s = &g_device_state;
    RhiImage *image = s->rhi_scene_image;
    RhiView *rtv = s->rhi_default_rtv, *srv = s->rhi_scene_srv;

    s->rhi_scene_image = g_vr_t[slot].img;
    s->rhi_default_rtv = g_vr_t[slot].rtv;
    s->rhi_scene_srv = g_vr_t[slot].srv;
    g_vr_t[slot].img = image;
    g_vr_t[slot].rtv = rtv;
    g_vr_t[slot].srv = srv;
    if (!g_cur_rt)
        rhi_set_render_target(s->rhi_default_rtv, g_cur_ds ? g_cur_ds->dsv : NULL);
}

static void vr_slot_destroy(int slot)
{
    rhi_view_destroy(g_vr_t[slot].srv); g_vr_t[slot].srv = NULL;
    rhi_view_destroy(g_vr_t[slot].rtv); g_vr_t[slot].rtv = NULL;
    rhi_image_destroy(g_vr_t[slot].img); g_vr_t[slot].img = NULL;
}

/* ----------------------------------------------------------------
 * Single pass: the title's own frame draws both eyes
 *
 * With a device that draws multiview (xbox_vr_single_pass), the scene and
 * the device's depth are two-layer images for the whole run, and while the
 * title is shown in stereo each draw to the screen reaches both layers at
 * once: its vertex stage moves the clip position the title's transform made
 * into each eye's (d3d8_vr_eyes.h), by matrices worked out here per draw
 * from what the draw is (vr_core_eye_clip):
 *
 *   3D through the title's projection  the eye's lens, the eye's place, and
 *                                      the hand for the title's gun draws
 *   the HUD's 2D (CENTRE .. EDGE)      a plane fixed to the head
 *   other 2D (fades, glows, backdrops) unchanged: the same in both eyes
 *   offscreen targets                  unchanged (inputs to the picture,
 *                                      one layer, not multiview)
 *
 * On the virtual screen (menus, cutscenes) nothing changes either and the
 * runtime shows the left layer. Nothing is drawn twice and nothing is kept.
 * ---------------------------------------------------------------- */

/* The device's own scene while a headset's image is the scene target
 * (xbox_D3D8VrSceneTarget, below). */
static struct {
    RhiImage *img;
    RhiView  *rtv, *srv, *layer[D3D8_VR_VIEWS];
    RhiView  *left_rtv;                 /* its left eye as a target (keep) */
    int       in;
} g_vr_own;

static void vr_layers_destroy(void)
{
    int i;

    xbox_D3D8VrSceneTarget(NULL, NULL, NULL, 0);    /* the device's own scene back first */
    rhi_view_destroy(g_vr_own.left_rtv);
    g_vr_own.left_rtv = NULL;

    for (i = 0; i < D3D8_VR_VIEWS; i++) {
        rhi_view_destroy(g_vr_layer_srv[i]);
        g_vr_layer_srv[i] = NULL;
    }
    rhi_buffer_destroy(g_vr_eye_cb);
    g_vr_eye_cb = NULL;
}

/* What the eyes' buffer holds: uploaded again only when a draw needs other
 * matrices, which in a level is a few times a frame (the projection is set
 * once or twice, the HUD's plane once). */
static D3D8VrEyes g_vr_eye_held;
static int g_vr_eye_held_valid;

static void vr_eye_cb_put(const D3D8VrEyes *want)
{
    void *mapped;

    if (!g_vr_eye_cb || (g_vr_eye_held_valid && !memcmp(want, &g_vr_eye_held, sizeof *want)))
        return;
    mapped = rhi_buffer_map(g_vr_eye_cb, RHI_MAP_WRITE_DISCARD);
    if (!mapped)
        return;
    memcpy(mapped, want, sizeof *want);
    rhi_buffer_unmap(g_vr_eye_cb);
    g_vr_eye_held = *want;
    g_vr_eye_held_valid = 1;
}

/* The HUD's own layer (below). */
static struct {
    RhiView *rtv;
    UINT     w, h;
    int      cleared;
    unsigned drawn;                     /* pieces drawn into this image (bits) */
    /* Each piece's last matrix, viewport and part (a fade goes over them),
     * and the draw in hand's piece's. */
    struct { float k[16], vp[4]; int part[4]; } piece[VR_HUD_PIECES], now;
} g_hud_layer;
static int hud_layer_fade_draw(void);

/* The eyes' matrices for the draw about to be made. Its piece of the HUD's
 * own layer when it goes there instead (on the side list, the piece's
 * matrix in the buffer: vr_draw_now draws it into the layer); -2 when it is
 * a fade over the whole screen that goes over the layer too; else -1. */
static int vr_eyes_for_draw(void)
{
    D3D8VrEyes want;
    float proj[16], mv[16], k[48];
    int has_mv = 0, kind = -1, own_copy = 0;
    DWORD haze = 0;
    float haze_extent[2] = { 1.0f, 1.0f };

    if (!g_vr_layers)
        return -1;
    if (!g_vr_eye_cb) {
        RhiBufferDesc bd;

        memset(&bd, 0, sizeof bd);
        bd.size = sizeof(D3D8VrEyes);
        bd.usage = RHI_USAGE_DYNAMIC;
        bd.bind = RHI_BIND_UNIFORM;
        bd.cpu_access = RHI_CPU_WRITE;
        memset(&g_vr_eye_held, 0, sizeof g_vr_eye_held);
        g_vr_eye_cb = rhi_buffer_create(&bd, &g_vr_eye_held);
        g_vr_eye_held_valid = 1;
        if (!g_vr_eye_cb)
            return -1;
    }
    rhi_set_uniform_buffers(RHI_STAGE_VERTEX, D3D8_VR_EYES_SLOT, 1, &g_vr_eye_cb);

    memset(&want, 0, sizeof want);
    if (vr_eyes_on_screen() && xbox_vr_eyes_now()) {
        if (g_2d_screen_space) {
            int p = g_2d_placement;
            const DWORD *rs = d3d8_GetRenderStates();
            if (p >= XBOX_D3D8_2D_GUN_LEFT && p <= XBOX_D3D8_2D_WRIST_B) {
                /* The title's HUD 2D for one gun, or the wrist: onto a
                 * plane there. */
                vr_core_set_gun_hud_screen((float)d3d8_GetGuestWidth(), (float)d3d8_GetGuestHeight());
                kind = VR_EYES_GUN_HUD_LEFT + (p - XBOX_D3D8_2D_GUN_LEFT);
            } else if (p >= XBOX_D3D8_2D_CENTRE && p <= XBOX_D3D8_2D_EDGE)
                kind = VR_EYES_HUD;
            /* A sprite the title says belongs at the muzzle of the gun it
             * is drawn for (xbox_vr_set_gun_sprites_at_muzzle: a charge's
             * glow): onto the hand at the muzzle, whatever its depth, and
             * whether or not it was drawn as a light's glow. Only a
             * depth-tested one at the world's depths is taken for the gun's
             * below; TimeSplitters 2's Lasergun glow was not, and followed
             * the head where the game's own gun would be. */
            else if (vr_core_gun_sprites_at_muzzle() &&
                     (p == XBOX_D3D8_2D_AUTO || p == XBOX_D3D8_2D_GLOW) && g_vr_2d_known &&
                     !g_vr_2d_full && !draw_reads_full_screen_copy() &&
                     (xbox_vr_draw_tag() == XBOX_VR_TAG_GUN_LEFT ||
                      xbox_vr_draw_tag() == XBOX_VR_TAG_GUN_RIGHT)) {
                static unsigned long said;
                kind = xbox_vr_draw_tag() == XBOX_VR_TAG_GUN_LEFT ? VR_EYES_GUN_2D_LEFT
                                                                  : VR_EYES_GUN_2D_RIGHT;
                vr_core_set_sprite_mid(g_vr_2d_mid[0], g_vr_2d_mid[1]);
                if (said++ < 6 || said % 600 == 0)
                    fprintf(stderr, "[VR] a gun's sprite for its muzzle (%lu): %u vertices, z %.4f..%.4f "
                            "(%u at the world's depths), depth test %s, %s, middle %.3f %.3f\n", said,
                            g_vr_2d_n, (double)g_vr_2d_zlo, (double)g_vr_2d_zhi, g_vr_2d_n_world,
                            rs && rs[D3DRS_ZENABLE] && rs[D3DRS_ZFUNC] != D3DCMP_ALWAYS ? "on" : "off",
                            p == XBOX_D3D8_2D_GLOW ? "drawn as a light's glow" : "placed nowhere",
                            (double)g_vr_2d_mid[0], (double)g_vr_2d_mid[1]);
            }
            else if (p == XBOX_D3D8_2D_GLOW) {
                float gx, gy, gd, gs, gw = (float)d3d8_GetGuestWidth(), gh = (float)d3d8_GetGuestHeight();
                static unsigned long drawn, found, handed_other;
                drawn++;
                if (g_vr_glow_c_ok && gw > 0.0f && gh > 0.0f &&
                    xbox_vr_glow_find(g_vr_glow_c[0], g_vr_glow_c[1], &gd, &gs)) {
                    /* This draw's own glow, by where it is: its middle, depth
                     * and shrink, whatever the title handed over last. */
                    float hx, hy;
                    found++;
                    if (xbox_vr_glow_mid(&hx, &hy) &&
                        ((hx - g_vr_glow_c[0]) * (hx - g_vr_glow_c[0]) +
                         (hy - g_vr_glow_c[1]) * (hy - g_vr_glow_c[1])) > 4.0f)
                        handed_other++;
                    vr_core_set_sprite_mid(2.0f * g_vr_glow_c[0] / gw - 1.0f,
                                           1.0f - 2.0f * g_vr_glow_c[1] / gh);
                    xbox_vr_set_glow_depth(gd);
                    xbox_vr_set_sprite_scale(gs);
                    if (gd > 0.0f && vr_core_glow_ztest()) {
                        /* At its light's depth, tested against each eye's
                         * own (nothing written): a train or a wall in front
                         * of the lamp hides its glow in that eye. The title
                         * draws it with no test, hidden only by its own
                         * one-eyed visibility test, frames late. Its own
                         * states are put back for the next draw. */
                        DWORD *w = g_device_state.render_states;
                        DWORD ze = w[D3DRS_ZENABLE], zw = w[D3DRS_ZWRITEENABLE], zf = w[D3DRS_ZFUNC];
                        w[D3DRS_ZENABLE] = ze ? ze : 1;   /* its own kind (Z or W) where set */
                        w[D3DRS_ZWRITEENABLE] = 0;
                        w[D3DRS_ZFUNC] = D3DCMP_LESSEQUAL;
                        d3d8_states_apply_depth();
                        w[D3DRS_ZENABLE] = ze;
                        w[D3DRS_ZWRITEENABLE] = zw;
                        w[D3DRS_ZFUNC] = zf;
                    }
                } else if (xbox_vr_glow_mid(&gx, &gy) && gw > 0.0f && gh > 0.0f) {
                    vr_core_set_sprite_mid(2.0f * gx / gw - 1.0f, 1.0f - 2.0f * gy / gh);
                } else {
                    vr_core_set_sprite_mid(g_vr_2d_mid[0], g_vr_2d_mid[1]);
                }
                if (drawn % 3000 == 0)
                    fprintf(stderr, "[VR] glows: %lu drawn, %lu found by where they are, %lu of "
                            "those handed another glow's middle\n", drawn, found, handed_other);
                kind = VR_EYES_GLOW;
            }
            /* A heat haze: part of the screen bent from a copy of it (the
             * title's flames, a hot gun). Its pieces go along their rays to
             * a plane facing the eyes, and each eye bends its own picture
             * (d3d8_vr_eyes.h). Flat on the view, it sat at infinity where
             * the 170-degree camera had crowded it, and both eyes showed
             * the left eye's picture through it. */
            else if (draw_reads_full_screen_copy() && g_vr_2d_known && !g_vr_2d_full &&
                     p == XBOX_D3D8_2D_AUTO && (haze = vr_haze_stages(haze_extent)) != 0)
                kind = VR_EYES_HAZE;
            /* A sprite the title projects while it draws a gun (the tag
             * says whose), with depth: a muzzle flash, which goes with the
             * gun onto its hand. TimeSplitters 2's Tommy gun flash sat
             * where the game's own gun is, between the hands. */
            else if (g_vr_2d_depth_ok && rs && rs[D3DRS_ZENABLE] &&
                     rs[D3DRS_ZFUNC] != D3DCMP_ALWAYS && !draw_reads_full_screen_copy() &&
                     (xbox_vr_draw_tag() == XBOX_VR_TAG_GUN_LEFT ||
                      xbox_vr_draw_tag() == XBOX_VR_TAG_GUN_RIGHT))
                kind = xbox_vr_draw_tag() == XBOX_VR_TAG_GUN_LEFT ? VR_EYES_GUN_2D_LEFT
                                                                  : VR_EYES_GUN_2D_RIGHT;
            /* A sprite the title projected to the screen itself and tests
             * against the world's depth (lamps, flames, glows), at a depth
             * the world's lie in: put back in the world for each eye. Drawn
             * the same in both eyes it sat on the head. Fades and full-screen
             * passes test no depth (ALWAYS) and stay as they are. */
            else if (g_vr_2d_depth_ok && rs && rs[D3DRS_ZENABLE] &&
                     rs[D3DRS_ZFUNC] != D3DCMP_ALWAYS && !draw_reads_full_screen_copy()) {
                kind = VR_EYES_WORLD_2D;
                vr_core_set_sprite_mid(g_vr_2d_mid[0], g_vr_2d_mid[1]);
                vr_core_set_sprite_z(g_vr_2d_zmid);
                vr_core_set_sprite_box(g_vr_2d_box[0], g_vr_2d_box[1], g_vr_2d_box[2], g_vr_2d_box[3],
                                       g_vr_2d_zbox[0], g_vr_2d_zbox[1]);
                if (g_vr_2d_n_world * 4 < g_vr_2d_n * 3) {
                    /* One that used to be left on the head (vr_2d_wild):
                     * the first 6, then one in 500. */
                    static unsigned long mixed;
                    if (mixed++ < 6 || mixed % 500 == 0)
                        fprintf(stderr, "[VR] sprites put back in the world with part of their batch off "
                                "the screen's depths (%lu): %u vertices drawn, %u at the world's depths, "
                                "z %.4f..%.4f\n", mixed, g_vr_2d_n, g_vr_2d_n_world,
                                (double)g_vr_2d_zlo, (double)g_vr_2d_zhi);
                }
            }
            /* 2D the title placed nowhere, short of the whole screen (a
             * turret's sight, a scope), on the HUD's plane: flat on the view
             * it sits at infinity, apart from the HUD (the VR menu's OTHER
             * 2D, vr_loose_2d). Fades and full-screen passes stay as they are. */
            else if (p == XBOX_D3D8_2D_AUTO && vr_core_loose_2d() && !g_vr_2d_full &&
                     !draw_reads_full_screen_copy())
                kind = VR_EYES_HUD;
            /* A 2D draw the title placed nowhere that tests the world's
             * depth but was not put back in the world: on the HUD's plane or
             * flat, it follows the head. Why, in the log: the first 12, then
             * one in 3000 (TimeSplitters 2's flames). */
            if (p == XBOX_D3D8_2D_AUTO && rs && rs[D3DRS_ZENABLE] && rs[D3DRS_ZFUNC] != D3DCMP_ALWAYS &&
                (kind < 0 || kind == VR_EYES_HUD)) {
                static unsigned long flat;
                if (flat++ < 12 || flat % 500 == 0)
                    fprintf(stderr, "[VR] a depth-tested 2D draw left %s (%lu): %u vertices drawn, %u at the "
                            "world's depths, z %.4f..%.4f, %s, %sreads a copy of the screen\n",
                            kind < 0 ? "flat" : "on the HUD's plane", flat, g_vr_2d_n, g_vr_2d_n_world,
                            (double)g_vr_2d_zlo, (double)g_vr_2d_zhi,
                            !g_vr_2d_known ? "extent unknown" : g_vr_2d_full ? "the whole screen" : "part of it",
                            draw_reads_full_screen_copy() ? "" : "no ");
            }
            /* Where the 2D that tests the world's depth went, every 600
             * frames in which there was any: a flame that follows the head
             * was not put back in the world, and this says where it went
             * instead. */
            if (rs && rs[D3DRS_ZENABLE] && rs[D3DRS_ZFUNC] != D3DCMP_ALWAYS) {
                static unsigned long n_world, n_mixed, n_gun, n_glow, n_haze, n_hud, n_flat, since;
                if (kind == VR_EYES_WORLD_2D) {
                    n_world++;
                    if (g_vr_2d_n_world * 4 < g_vr_2d_n * 3)
                        n_mixed++;
                } else if (kind == VR_EYES_GUN_2D_LEFT || kind == VR_EYES_GUN_2D_RIGHT) {
                    n_gun++;
                } else if (kind == VR_EYES_GLOW) {
                    n_glow++;
                } else if (kind == VR_EYES_HAZE) {
                    n_haze++;
                } else if (kind == VR_EYES_HUD || VR_EYES_ON_HAND(kind)) {
                    n_hud++;
                } else {
                    n_flat++;
                }
                if (g_late_frames - since >= 600) {
                    fprintf(stderr, "[VR] 2D that tests depth, %lu frames: %lu draws put back in the world "
                            "(%lu with part of the batch off the screen's depths), %lu with a gun onto "
                            "its hand, %lu glows, %lu hazes, %lu on the HUD's plane or a hand's, %lu left "
                            "flat\n", g_late_frames - since, n_world, n_mixed, n_gun, n_glow, n_haze,
                            n_hud, n_flat);
                    n_world = n_mixed = n_gun = n_glow = n_haze = n_hud = n_flat = 0;
                    since = g_late_frames;
                }
            }
            /* 2D left flat over both eyes that reads a copy of the whole
             * screen, over part of it (a draw over all of it is left out,
             * vr_skip_draw): the copy is the left eye's picture alone, so
             * the right eye showed the left's there, shifted by the eyes'
             * difference -- lights and edges flashing in the right eye
             * whenever the title copied the screen (in Siberia's
             * interiors). Each eye now reads its own half of the copy's
             * two-eye image at the same place on the screen (d3d8_vr_eyes.h,
             * vr_copy_tc), the draw otherwise as it was.
             * RECOMP_VR_FLAT_COPY_EYES=0: as before. */
            if (kind < 0 && g_vr_2d_known && !g_vr_2d_full && draw_reads_full_screen_copy()) {
                static int on = -1;
                static unsigned long seen, missed;
                if (on < 0) {
                    const char *v = getenv("RECOMP_VR_FLAT_COPY_EYES");
                    on = !(v && *v == '0');
                }
                haze = vr_haze_stages(haze_extent);
                own_copy = on && haze != 0;
                if (own_copy)
                    seen++;
                else
                    missed++;
                if ((own_copy && (seen <= 8 || seen % 3000 == 0)) || (!own_copy && (missed <= 4 || missed % 3000 == 0)))
                    fprintf(stderr, "[VR] flat 2D reading a copy of the whole screen (%lu %s): placement %d, "
                            "tag %d, %u vertices, middle %.3f %.3f, z %s %lu, %s, stages %lx%s\n",
                            own_copy ? seen : missed, own_copy ? "each eye its own" : "the left eye's in both",
                            p, xbox_vr_draw_tag(), g_vr_2d_n, (double)g_vr_2d_mid[0], (double)g_vr_2d_mid[1],
                            rs && rs[D3DRS_ZENABLE] ? "on" : "off", rs ? (unsigned long)rs[D3DRS_ZFUNC] : 0ul,
                            rs && rs[D3DRS_ALPHABLENDENABLE] ? "blended" : "opaque", (unsigned long)haze,
                            !on ? " (RECOMP_VR_FLAT_COPY_EYES=0)" : haze ? "" : " (no two-eye copy)");
            }
        } else if (d3d8_shaders_draw_is_program()) {
            if (d3d8_vsh_bound_projection_rows(proj, mv, &has_mv))
                kind = VR_EYES_WORLD;
        } else {
            /* Fixed function: clip = v World View Projection, row vectors,
             * so the projection's rows as a column-vector matrix are its
             * columns. Only a real perspective one (w from z): a title that
             * folds its projection into the world matrix leaves an identity
             * here, and such a draw is left as it is. */
            const D3DMATRIX *pm = &g_device_state.transforms[D3DTS_PROJECTION];
            const float *m = (const float *)pm;
            int r, c;
            for (r = 0; r < 4; r++)
                for (c = 0; c < 4; c++)
                    proj[r * 4 + c] = m[c * 4 + r];
            if (proj[14] != 0.0f && proj[15] == 0.0f)
                kind = VR_EYES_WORLD;
        }
        if (kind == VR_EYES_WORLD) {
            int tag = xbox_vr_draw_tag();
            if (tag == XBOX_VR_TAG_GUN_LEFT || tag == XBOX_VR_TAG_GUN_LEFT_PART)
                kind = VR_EYES_GUN_LEFT;
            else if (tag == XBOX_VR_TAG_GUN_RIGHT || tag == XBOX_VR_TAG_GUN_RIGHT_PART)
                kind = VR_EYES_GUN_RIGHT;
        }
    }
    /* Lights late, once they are drawn this frame: 2D laid flat over both
     * eyes (kind -1: a fade, TimeSplitters 2's invisible strips round the
     * screen's edge at depth 0.001 for its crosshair, which VR hides) writes
     * no depth. In the eyes that depth stands for nothing, and written it
     * would take the depth back into a pass of its own after the lights
     * (rhi_vulkan.c, depth_free_join): 21 headset frames traced were all
     * two passes without those strips' depth. */
    if (kind < 0 && g_2d_screen_space && d3d8_lights_drawn_late()) {
        DWORD *w = g_device_state.render_states;
        if (w[D3DRS_ZENABLE] && w[D3DRS_ZWRITEENABLE]) {
            DWORD zw = w[D3DRS_ZWRITEENABLE];
            w[D3DRS_ZWRITEENABLE] = 0;
            d3d8_states_apply_depth();
            w[D3DRS_ZWRITEENABLE] = zw;
        }
    }
    if (g_late_trace_n > 0)           /* lights late's research trace: where the draw above went */
        fprintf(stderr, "[D3D8] lights late trace %lu:   in the eyes as kind %d%s\n", g_late_frames, kind,
                g_vr_2d_known ? (g_vr_2d_full ? ", the whole screen" : ", part of the screen") : "");
    /* RECOMP_D3D8_2D_TAGS: how this screen-space draw is put into the eyes,
     * counted against its tag (two_d_tag_note just measured it). */
    if (g_tag_log > 0 && g_2d_screen_space && vr_eyes_on_screen() && g_tag_last >= 0 &&
        g_tag_last < g_tag_count) {
        int c = kind == VR_EYES_HUD ? 0 : kind == VR_EYES_WORLD_2D ? 1 : kind == VR_EYES_GLOW ? 2 :
                kind == VR_EYES_HAZE ? 3 :
                (kind == VR_EYES_GUN_2D_LEFT || kind == VR_EYES_GUN_2D_RIGHT || VR_EYES_ON_HAND(kind)) ? 4 : 5;
        g_tag_stats[g_tag_last].kinds[c]++;
        g_tag_last = -1;
    }
    /* A piece of the title's HUD, with the HUD's own layer to draw it into:
     * there instead, on the side list (vr_draw_now, hud_layer_draw). */
    if (g_hud_layer.rtv && (kind == VR_EYES_HUD || VR_EYES_ON_HAND(kind))) {
        int piece;
        vr_core_set_gun_hud_screen((float)d3d8_GetGuestWidth(), (float)d3d8_GetGuestHeight());
        piece = vr_core_hud_layer_draw(kind, pixel_offset(), g_hud_layer.now.k, g_hud_layer.now.vp,
                                       g_hud_layer.now.part);
        if (piece >= 0 && rhi_side(1)) {
            memcpy(want.k, g_hud_layer.now.k, sizeof g_hud_layer.now.k);
            want.enable[0] = 1.0f;
            vr_eye_cb_put(&want);
            return piece;
        }
    }
    if (kind >= 0) {
        /* The draw's own slice of depth (its program's c58/c59): the
         * world's goes with the projection the sprites are put back
         * through, and a sprite drawn in another (a title's gun's) is put
         * back from its own (vr_core_set_draw_depth). */
        float za = 1.0f, zb = 0.0f;
        int own = d3d8_shaders_draw_is_program() && d3d8_vsh_bound_depth_map(&za, &zb);
        vr_core_set_draw_depth(za, zb, own);
    }
    if (kind >= 0 &&
        vr_core_eye_clip(kind == VR_EYES_HUD || VR_EYES_ON_HAND(kind) ? NULL : proj, kind,
                         has_mv ? mv : NULL, k)) {
        memcpy(want.k, k, sizeof want.k);
        want.enable[0] = 1.0f;
        want.enable[1] = (float)vr_core_scope_rect();
        if (kind == VR_EYES_HAZE) {
            DWORD s;
            want.copy[0] = haze_extent[0];
            want.copy[1] = haze_extent[1];
            want.copy[2] = (float)haze;
            for (s = 0; s < 4; s++)
                if (haze & (1u << s)) {
                    D3D8Texture *tex = (D3D8Texture *)d3d8_GetStageTexture(s);
                    rhi_set_textures(s, 1, &tex->vr_sbs_srv);
                }
            g_vr_haze_stages = haze;
            {
                static int said;
                if (!said++)
                    fprintf(stderr, "[VR] a heat haze (part of the screen bent from a copy of "
                            "it): placed along its rays, each eye bending its own picture\n");
            }
        }
        /* RECOMP_VR_DIAG: what each eye is handed for a gun draw. */
        if (g_vrdiag_full && (kind == VR_EYES_GUN_LEFT || kind == VR_EYES_GUN_RIGHT)) {
            int e, r;
            for (e = 0; e < 2; e++)
                for (r = 0; r < 4; r++)
                    fprintf(stderr, "[VR-DIAG]     eye %d K r%d % .6g % .6g % .6g % .6g\n", e, r,
                            (double)k[e * 16 + r * 4], (double)k[e * 16 + r * 4 + 1],
                            (double)k[e * 16 + r * 4 + 2], (double)k[e * 16 + r * 4 + 3]);
        }
    }
    if (own_copy) {
        /* Flat 2D reading the screen's copy (above): where it was in every
         * view (K the identity, the scope's view too, as an unmatched draw
         * reaches it), each eye's copy from its own half. */
        int v;
        DWORD s;
        memset(want.k, 0, sizeof want.k);
        for (v = 0; v < D3D8_VR_VIEWS; v++)
            for (s = 0; s < 4; s++)
                want.k[v * 4 + s][s] = 1.0f;
        want.enable[0] = 1.0f;
        want.enable[1] = 0.0f;
        want.copy[0] = haze_extent[0];
        want.copy[1] = haze_extent[1];
        want.copy[2] = (float)haze;
        for (s = 0; s < 4; s++)
            if (haze & (1u << s)) {
                D3D8Texture *tex = (D3D8Texture *)d3d8_GetStageTexture(s);
                rhi_set_textures(s, 1, &tex->vr_sbs_srv);
            }
        g_vr_haze_stages = haze;
    }
    vr_eye_cb_put(&want);
    return kind < 0 && g_hud_layer.drawn && g_2d_screen_space && vr_eyes_on_screen() &&
           xbox_vr_eyes_now() && hud_layer_fade_draw() ? -2 : -1;
}

/* ----------------------------------------------------------------
 * The HUD's own layer
 *
 * With an image of the runtime's handed over for it (xbox_D3D8VrHudLayer,
 * once a title frame), each draw of the title's HUD that would go onto a
 * plane in the eyes -- ahead, on a gun, on the wrist -- is drawn into that
 * piece's part of the image instead, through vr_core's matrix from the
 * title's screen to the part (vr_core_hud_layer_draw); the runtime shows
 * each part as a quad that the compositor places for every headset frame,
 * so the HUD keeps its sharpness however the eyes' pictures are turned,
 * stretched or foveated (vr_core.c, "the HUD's own layer"). The title's
 * blend is made the layer's (d3d8_states_hud_layer_blend), its scissor
 * becomes the part's, and the draw goes on the renderer's side list
 * (rhi_side): drawn among the scene's own, each would end the eyes' pass
 * and begin it again, and on a tiled GPU every break writes out and reads
 * back both eyes' pictures. The side list is drawn once, as the frame is
 * shown (xbox_D3D8VrHudLayerEnd).
 * ---------------------------------------------------------------- */

void xbox_D3D8VrHudLayer(RhiView *rtv, UINT w, UINT h)
{
    g_hud_layer.rtv = rtv;
    g_hud_layer.w = w;
    g_hud_layer.h = h;
    g_hud_layer.cleared = 0;
    g_hud_layer.drawn = 0;
}

unsigned xbox_D3D8VrHudLayerEnd(void)
{
    unsigned drawn = g_hud_layer.drawn;

    if (g_hud_layer.cleared)
        rhi_side_flush();
    xbox_D3D8VrHudLayer(NULL, 0, 0);
    return drawn;
}

/* A fade the layer goes under too: a draw over the whole screen, blended
 * over it by its alpha, after a piece of the HUD this frame -- the screen
 * going to black as a player dies, which on the console covered the HUD
 * with the rest. Not a copy of the screen bent or blurred. */
static int hud_layer_fade_draw(void)
{
    const DWORD *rs = d3d8_GetRenderStates();

    return rs && g_vr_2d_known && g_vr_2d_full && rs[D3DRS_ALPHABLENDENABLE] &&
           rs[D3DRS_SRCBLEND] == D3DBLEND_SRCALPHA && rs[D3DRS_DESTBLEND] == D3DBLEND_INVSRCALPHA &&
           (rs[D3DRS_COLORWRITEENABLE] & 7) && !draw_reads_full_screen_copy();
}

/* The viewport onto a piece's part, and the scissor round the part. 2D the
 * title placed nowhere (on the HUD ahead, loose) keeps the title's own
 * scissor too, in its screen's pixels, there: placed HUD does not, as in
 * the eyes (d3d8_GetScissor). */
static void hud_layer_place(const float v[4], const int part[4], int loose)
{
    RhiViewport vp;
    RhiRect sc;

    vp.x = v[0];
    vp.y = v[1];
    vp.width = v[2];
    vp.height = v[3];
    vp.min_depth = 0.0f;
    vp.max_depth = 1.0f;
    rhi_set_viewports(1, &vp);
    sc.left = part[0];
    sc.top = part[1];
    sc.right = part[0] + part[2];
    sc.bottom = part[1] + part[3];
    if (loose && g_scissor_enabled && d3d8_GetGuestWidth() && d3d8_GetGuestHeight()) {
        float sx = (float)part[2] / (float)d3d8_GetGuestWidth();
        float sy = (float)part[3] / (float)d3d8_GetGuestHeight();
        int32_t l = part[0] + (int32_t)(g_scissor.left * sx), t = part[1] + (int32_t)(g_scissor.top * sy);
        int32_t r = part[0] + (int32_t)(g_scissor.right * sx), b = part[1] + (int32_t)(g_scissor.bottom * sy);
        if (l > sc.left) sc.left = l;
        if (t > sc.top) sc.top = t;
        if (r < sc.right) sc.right = r;
        if (b < sc.bottom) sc.bottom = b;
        if (sc.right < sc.left) sc.right = sc.left;
        if (sc.bottom < sc.top) sc.bottom = sc.top;
    }
    rhi_set_scissor(&sc);
}

static void hud_layer_issue(int indexed, uint32_t n, uint32_t first, int32_t base)
{
    if (indexed)
        rhi_draw_indexed(n, first, base);
    else
        rhi_draw(n, first);
}

/* The draw vr_eyes_for_draw put on the layer (the side list entered, the
 * piece's matrix in the buffer): into its part, then everything as it was
 * and the frame's own list again. */
static void hud_layer_draw(int piece, int indexed, uint32_t n, uint32_t first, int32_t base)
{
    RhiOutputState out;

    rhi_output_save(&out);
    rhi_set_render_target(g_hud_layer.rtv, NULL);
    if (!g_hud_layer.cleared) {
        static const float none[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        rhi_clear_color(g_hud_layer.rtv, none);
        g_hud_layer.cleared = 1;
    }
    hud_layer_place(g_hud_layer.now.vp, g_hud_layer.now.part, g_2d_placement == XBOX_D3D8_2D_AUTO);
    rhi_set_blend_state(d3d8_states_hud_layer_blend(0), NULL, 0xFFFFFFFF);
    rhi_set_raster_state(d3d8_states_hud_layer_raster());
    hud_layer_issue(indexed, n, first, base);
    /* Back while still on the side list: its own scope is the one a change
     * of target would end. */
    rhi_output_restore(&out);
    d3d8_states_hud_layer_done();
    rhi_side(0);
    g_hud_layer.drawn |= 1u << piece;
    g_hud_layer.piece[piece] = g_hud_layer.now;
    {
        static int said;
        if (!said++)
            fprintf(stderr, "[VR] the HUD on its own layer: drawn into a %ux%u image of the runtime's, "
                    "shown as quads\n", g_hud_layer.w, g_hud_layer.h);
    }
}

/* A fade over the screen (hud_layer_fade_draw), drawn after it was drawn
 * in the eyes: into each piece's part drawn so far, darkening (d3d8_states_
 * hud_layer_blend). */
static void hud_layer_fade(int indexed, uint32_t n, uint32_t first, int32_t base)
{
    RhiOutputState out;
    D3D8VrEyes want;
    int p;

    if (!g_hud_layer.rtv || !g_hud_layer.drawn || !rhi_side(1))
        return;
    rhi_output_save(&out);
    rhi_set_render_target(g_hud_layer.rtv, NULL);
    rhi_set_blend_state(d3d8_states_hud_layer_blend(1), NULL, 0xFFFFFFFF);
    rhi_set_raster_state(d3d8_states_hud_layer_raster());
    for (p = 0; p < VR_HUD_PIECES; p++) {
        if (!(g_hud_layer.drawn & (1u << p)))
            continue;
        memset(&want, 0, sizeof want);
        memcpy(want.k, g_hud_layer.piece[p].k, sizeof g_hud_layer.piece[p].k);
        want.enable[0] = 1.0f;
        vr_eye_cb_put(&want);
        hud_layer_place(g_hud_layer.piece[p].vp, g_hud_layer.piece[p].part, 0);
        hud_layer_issue(indexed, n, first, base);
    }
    rhi_output_restore(&out);
    d3d8_states_hud_layer_done();
    rhi_side(0);
}

/* For a few frames when the title asks (xbox_D3D8TraceFullScreen:
 * TimeSplitters 2 at a death and as the level's end screen opens), each draw
 * over the whole screen and how it went: the eyes, the HUD's layer, the
 * fade the layer takes too; its blend, what it writes, its texture and
 * texture factor. For a flash nobody has found in the values the title
 * draws with. */
static volatile int g_fs_trace;
static unsigned g_fs_trace_frame, g_fs_trace_lines;

void xbox_D3D8TraceFullScreen(int frames)
{
    g_fs_trace_frame = 0;
    g_fs_trace = frames;
}

static void fs_trace_draw(int piece)
{
    const DWORD *rs;

    if (g_fs_trace <= 0 || !g_vr_2d_known || !g_vr_2d_full || g_fs_trace_lines >= 600 ||
        !(rs = d3d8_GetRenderStates()))
        return;
    g_fs_trace_lines++;
    fprintf(stderr, "[D3D8] full screen +%u: %s, placement %d; blend %lu %lu-%lu op %lu, alpha "
            "test %lu, colour write %lX, z %lu/%lu; texture %s, factor %08lX, haze %lu\n",
            g_fs_trace_frame, piece >= 0 ? "on the HUD's layer" : piece == -2 ? "the eyes, and over the HUD's layer"
            : "the eyes", (int)g_2d_placement, (unsigned long)rs[D3DRS_ALPHABLENDENABLE],
            (unsigned long)rs[D3DRS_SRCBLEND], (unsigned long)rs[D3DRS_DESTBLEND],
            (unsigned long)rs[D3DRS_BLENDOP], (unsigned long)rs[D3DRS_ALPHATESTENABLE],
            (unsigned long)rs[D3DRS_COLORWRITEENABLE], (unsigned long)rs[D3DRS_ZENABLE],
            (unsigned long)rs[D3DRS_ZWRITEENABLE], g_cur_textures[0] ? "yes" : "none",
            (unsigned long)rs[D3DRS_TEXTUREFACTOR], (unsigned long)g_vr_haze_stages);
}

static void fs_trace_frame_end(void)
{
    if (g_fs_trace > 0) {
        g_fs_trace--;
        g_fs_trace_frame++;
    }
}

static void vr_draw_now(int indexed, uint32_t n, uint32_t first, int32_t base)
{
    int piece = vr_eyes_for_draw();

    fs_trace_draw(piece);

    if (piece >= 0) {
        hud_layer_draw(piece, indexed, n, first, base);
        return;
    }
    hud_layer_issue(indexed, n, first, base);
    if (piece == -2)
        hud_layer_fade(indexed, n, first, base);
}

/* One eye of the layered scene, to resolve onto that eye's image; the
 * scene itself (its left eye) when it is not layered. */
struct RhiView *xbox_D3D8VrSceneLayerView(int layer, UINT *w, UINT *h)
{
    D3D8DeviceState *s = &g_device_state;

    if (w) *w = s->width;
    if (h) *h = s->height;
    if (!g_vr_layers || layer <= 0 || layer >= g_vr_layers || !s->rhi_scene_image)
        return s->rhi_scene_srv;
    if (!g_vr_layer_srv[layer])
        g_vr_layer_srv[layer] = rhi_view_create(s->rhi_scene_image, RHI_VIEW_SAMPLED,
                                                vr_layer_desc(RHI_FORMAT_R8G8B8A8_UNORM, layer));
    return g_vr_layer_srv[layer];
}

/* ----------------------------------------------------------------
 * Single pass, drawn straight to the headset
 *
 * A title frame drawn into one of the headset's own images (vr_openxr.c,
 * vr_direct): a layered image the scene's size and layers, from the
 * runtime's swap chain. The copy of each eye onto the headset's image then
 * goes: on the Quest 3 it was 2.8 ms of the GPU's 16 a frame, two
 * full-screen passes that read one picture and wrote another of the same
 * size. Swapped in the way frame interpolation's target is
 * (interp_target_swap), so whatever means "the back buffer" -- the title's
 * SetRenderTarget(NULL), screen copies, the lights, a dump -- means the
 * headset's image while it is in, through the views it comes with. Put
 * back before the image is handed to the runtime, which then owns it; with
 * `keep`, the left eye is first copied into the device's own scene, for
 * what reads "the screen" after it (the VR menu's screenshot, the virtual
 * screen's next frame). With anti-aliasing only into an image the runtime
 * made to be drawn with more samples than it holds (its render_samples, as
 * the device's own scene and depth have).
 * ---------------------------------------------------------------- */

int xbox_D3D8VrSceneShape(UINT *w, UINT *h, int *layers, int *samples)
{
    D3D8DeviceState *s = &g_device_state;
    RhiImage *own = g_vr_own.in ? g_vr_own.img : s->rhi_scene_image;
    RhiImageDesc d;

    if (!g_vr_layers || !own)
        return 0;
    rhi_image_get_desc(own, &d);
    *w = s->width;
    *h = s->height;
    *layers = g_vr_layers;
    *samples = d.render_samples > 1 ? (int)d.render_samples : 1;
    return 1;
}

/* Dynamic resolution: the images drawn into keep their size, and draws go
 * only into the part (rhi_image_set_render_extent), with 8 pixels more
 * cleared with the scene round its right and bottom edges, so a headset's
 * compositor filtering the part's edge never meets pixels nothing wrote
 * (its images come to each frame with undefined contents). */
static void act_tag(void)
{
    D3D8DeviceState *s = &g_device_state;
    UINT w = act_w(), h = act_h();
    UINT aw = w < s->width ? (w + 8 < s->width ? w + 8 : s->width) : 0;
    UINT ah = h < s->height ? (h + 8 < s->height ? h + 8 : s->height) : 0;

    if (aw || ah) {
        aw = aw ? aw : s->width;
        ah = ah ? ah : s->height;
    }
    rhi_image_set_render_extent(s->rhi_scene_image, aw, ah);
    rhi_image_set_render_extent(s->depth_image, aw, ah);
}

void xbox_D3D8SetSceneActive(UINT w, UINT h)
{
    D3D8DeviceState *s = &g_device_state;
    UINT ow = act_w(), oh = act_h();
    static unsigned said;

    if (!s->width || !s->height)
        return;
    if (!w || !h || (w >= s->width && h >= s->height)) {
        w = 0;
        h = 0;
    } else {
        if (w > s->width) w = s->width;
        if (h > s->height) h = s->height;
        if (w < 16) w = 16;
        if (h < 16) h = 16;
    }
    s->act_w = w;
    s->act_h = h;
    if (act_w() == ow && act_h() == oh)
        return;
    act_tag();
    if (!g_cur_rt)
        apply_host_viewport();          /* the viewport is kept, in host pixels */
    if (said++ < 20 || said % 500 == 0)
        fprintf(stderr, "[D3D8] scene drawn %ux%u of %ux%u (dynamic resolution)\n", act_w(), act_h(),
                s->width, s->height);
}

void xbox_D3D8SceneActive(UINT *w, UINT *h)
{
    if (w) *w = act_w();
    if (h) *h = act_h();
}

/* VR: the player's colour settings onto a frame that was drawn straight
 * into the headset's image, where it lies (d3d8_display.c, "The grade in
 * place"): every layer at once, in the pass the scene was drawn in when
 * that is still open (the lights' late pass leaves it so). 1 when applied;
 * 0 when the scene is the device's own (a copy onto the headset's images
 * follows, and grades), or the settings are ones only the copy can make. */
static int g_vr_graded;         /* the headset's image, as the scene, holds a picture graded in place */

int xbox_D3D8VrSceneGrade(void)
{
    D3D8DeviceState *s = &g_device_state;

    if (!g_vr_own.in || !s->rhi_default_rtv || !s->width || !s->height || g_vr_graded)
        return 0;
    g_vr_graded = d3d8_display_grade_in_place(s->rhi_default_rtv, s->width, s->height);
    return g_vr_graded;
}

int xbox_D3D8VrSceneTarget(struct RhiImage *img, struct RhiView *rtv,
                           struct RhiView *const *layer, int keep)
{
    D3D8DeviceState *s = &g_device_state;
    int i;

    if (!img) {
        if (!g_vr_own.in)
            return 1;
        if (keep && s->rhi_scene_srv && g_vr_own.img) {
            if (!g_vr_own.left_rtv)
                g_vr_own.left_rtv = rhi_view_create(g_vr_own.img, RHI_VIEW_RENDER_TARGET,
                                                    vr_layer_desc(RHI_FORMAT_R8G8B8A8_UNORM, 0));
            if (g_vr_own.left_rtv) {
                D3D8DisplayFit fit;
                fit.x = 0;
                fit.y = 0;
                fit.w = s->width;
                fit.h = s->height;
                /* The part drawn into (dynamic resolution), stretched over the
                 * whole of the own image: its render extent, from an earlier
                 * frame's part, would clip the copy (act_tag below tags it
                 * again for drawing). */
                rhi_image_set_render_extent(g_vr_own.img, 0, 0);
                /* (a picture the player's colour settings were blended onto
                 * where it lay, xbox_D3D8VrSceneGrade, is kept as it is: this
                 * resolve would make them again) */
                if (g_vr_graded)
                    d3d8_display_grade_done();
                d3d8_display_resolve_part(s->rhi_scene_srv, s->width, s->height, act_w(), act_h(),
                                          g_vr_own.left_rtv, fit);
            }
        }
        g_vr_graded = 0;                /* the scene is the device's own again */
        s->rhi_scene_image = g_vr_own.img;
        s->rhi_default_rtv = g_vr_own.rtv;
        s->rhi_scene_srv = g_vr_own.srv;
        for (i = 1; i < D3D8_VR_VIEWS; i++)
            g_vr_layer_srv[i] = g_vr_own.layer[i];
        memset(g_vr_own.layer, 0, sizeof g_vr_own.layer);
        g_vr_own.img = NULL;
        g_vr_own.rtv = g_vr_own.srv = NULL;
        g_vr_own.in = 0;
    } else {
        RhiImageDesc d;
        if (!g_vr_layers || g_interp_on || g_vr_slot >= 0 || !rtv || !layer || !layer[0] ||
            !(g_vr_own.in ? g_vr_own.img : s->rhi_scene_image))
            return 0;
        {
            /* Drawn with the device's depth, so with its samples: an
             * anti-aliased scene only into an image made for that too. */
            uint32_t own_samples, samples;
            rhi_image_get_desc(g_vr_own.in ? g_vr_own.img : s->rhi_scene_image, &d);
            own_samples = d.render_samples > 1 ? d.render_samples : 1;
            rhi_image_get_desc(img, &d);
            samples = d.render_samples > 1 ? d.render_samples : 1;
            if (samples != own_samples || d.width != s->width || d.height != s->height ||
                d.depth < (UINT)g_vr_layers)
                return 0;
        }
        for (i = 1; i < g_vr_layers; i++)
            if (!layer[i])
                return 0;
        if (!g_vr_own.in) {
            g_vr_own.img = s->rhi_scene_image;
            g_vr_own.rtv = s->rhi_default_rtv;
            g_vr_own.srv = s->rhi_scene_srv;
            for (i = 1; i < D3D8_VR_VIEWS; i++)
                g_vr_own.layer[i] = g_vr_layer_srv[i];
            g_vr_own.in = 1;
        }
        s->rhi_scene_image = img;
        s->rhi_default_rtv = rtv;
        s->rhi_scene_srv = layer[0];
        for (i = 1; i < D3D8_VR_VIEWS; i++)
            g_vr_layer_srv[i] = i < g_vr_layers ? layer[i] : NULL;
    }
    act_tag();                          /* the image now drawn into, at the part drawn into */
    if (!g_cur_rt)
        rhi_set_render_target(s->rhi_default_rtv, g_cur_ds ? g_cur_ds->dsv : NULL);
    return 1;
}

/* The scene's depth, every layer, as a 2D array shader input (the laser
 * sight's beam is hidden behind it), and its size; NULL without single
 * pass. Valid between a frame's last draw and the next frame's first. */
struct RhiView *xbox_D3D8VrSceneDepthView(UINT *w, UINT *h)
{
    static RhiView  *view;
    static RhiImage *of;
    RhiImageDesc dd;

    if (!g_vr_layers || !g_device_state.depth_image)
        return NULL;
    if (!view || of != g_device_state.depth_image) {
        RhiViewDesc vd;
        if (view)
            rhi_view_destroy(view);
        of = g_device_state.depth_image;
        memset(&vd, 0, sizeof vd);
        vd.format = RHI_FORMAT_D24_UNORM_S8_UINT;
        vd.dim = RHI_VIEW_DIM_2D_ARRAY;
        vd.mip_count = 1;
        vd.layer_count = (uint32_t)g_vr_layers;
        view = rhi_view_create(of, RHI_VIEW_SAMPLED, &vd);
    }
    rhi_image_get_desc(g_device_state.depth_image, &dd);
    if (w) *w = dd.width;
    if (h) *h = dd.height;
    return view;
}

void xbox_D3D8VrSetPass(int pass)
{
    g_vr_pass = pass;
}

BOOL d3d8_vr_eyes_layered(void)
{
    return g_vr_layers && xbox_vr_eyes_now();
}


static DWORD vr_haze_stages(float extent[2])
{
    DWORD s, mask = 0;

    for (s = 0; s < 4; s++) {
        IDirect3DBaseTexture8 *t = d3d8_GetStageTexture(s);
        D3D8Texture *tex = (D3D8Texture *)t;
        UINT w, h;

        if (!t || IDirect3DBaseTexture8_GetType(t) != D3DRTYPE_TEXTURE || !tex->screen_copy ||
            !tex->screen_copy_full)
            continue;
        if (!tex->vr_sbs_ok || !tex->vr_sbs_srv)
            return 0;                   /* one stage without it: the draw as it was */
        w = tex->width;
        h = tex->height;
        extent[0] = d3d8_format_is_linear(tex->d3d8_format) ? (float)w : 1.0f;
        extent[1] = d3d8_format_is_linear(tex->d3d8_format) ? (float)h : 1.0f;
        mask |= 1u << s;
    }
    return mask;
}

static void vr_haze_end(void)
{
    DWORD s;

    for (s = 0; s < 4 && g_vr_haze_stages; s++)
        if (g_vr_haze_stages & (1u << s)) {
            D3D8Texture *tex = (D3D8Texture *)d3d8_GetStageTexture(s);
            RhiView *v = tex ? tex->srv : NULL;
            rhi_set_textures(s, 1, &v);
        }
    g_vr_haze_stages = 0;
}

/* A draw that reads a copy of the whole screen: a glow or soften pass laid
 * back over the frame (TimeSplitters 2 does three a frame). */
static BOOL draw_reads_full_screen_copy(void)
{
    DWORD s;

    for (s = 0; s < 4; s++) {
        IDirect3DBaseTexture8 *tex = d3d8_GetStageTexture(s);
        if (tex && IDirect3DBaseTexture8_GetType(tex) == D3DRTYPE_TEXTURE &&
            ((D3D8Texture *)tex)->screen_copy && ((D3D8Texture *)tex)->screen_copy_full)
            return TRUE;
    }
    return FALSE;
}

/* Single-pass stereo: whether a copy of the whole screen into tex can be
 * left out because nothing drawn has read the last two made. In VR a full-
 * screen glow reading the copy is not drawn (xbox_D3D8VrSkipDraw), and the
 * copy cost the most of anything in the frame: to read the scene it ends
 * the pass the eyes are drawn in, and on a tiled GPU (a headset's) the
 * eyes' images are written out and read back whole. A copy something does
 * read (the handheld's map, a heat haze) is made: its reader marks it read,
 * and a copy left out while nothing read it is made again from the next
 * frame on. RECOMP_VR_KEEP_COPIES=1 makes every copy. */
BOOL d3d8_vr_copy_unneeded(D3D8Texture *tex)
{
    static int keep = -1;

    if (!g_vr_layers || !xbox_vr_eyes_now() || !tex || !tex->screen_copy)
        return FALSE;
    if (keep < 0) {
        const char *v = getenv("RECOMP_VR_KEEP_COPIES");
        keep = v && *v && strcmp(v, "0") != 0;
    }
    if (keep || tex->copies_unread < 2)
        return FALSE;
    {
        static int said;
        if (!said++)
            fprintf(stderr, "[VR] a copy of the whole screen nothing drawn reads is left out "
                    "(RECOMP_VR_KEEP_COPIES=1 makes it)\n");
    }
    return TRUE;
}

/* A draw that is drawn reads the screen copies bound to it. */
static void vr_copies_read(void)
{
    DWORD s;

    for (s = 0; s < 4; s++) {
        IDirect3DBaseTexture8 *tex = d3d8_GetStageTexture(s);
        if (tex && IDirect3DBaseTexture8_GetType(tex) == D3DRTYPE_TEXTURE &&
            ((D3D8Texture *)tex)->screen_copy)
            ((D3D8Texture *)tex)->copies_unread = 0;
    }
}

static BOOL vr_skip_draw(void);

BOOL xbox_D3D8VrSkipDraw(void)
{
    BOOL skip = vr_skip_draw();
    if (!skip && g_vr_layers)
        vr_copies_read();
    return skip;
}

static BOOL vr_skip_draw(void)
{
    int p = g_2d_placement;
    int hud = g_2d_screen_space && ((p >= XBOX_D3D8_2D_CENTRE && p <= XBOX_D3D8_2D_EDGE) ||
                                    (p >= XBOX_D3D8_2D_GUN_LEFT && p <= XBOX_D3D8_2D_WRIST_B));
    int hidden = g_2d_screen_space && p == XBOX_D3D8_2D_HIDDEN;

    /* Single-pass stereo: a copy of the screen is taken from the left eye
     * only (the scene's layer 0), so a full-screen glow drawn back from it
     * pasted the left eye's picture, offset, over the right one -- double
     * vision in the right eye -- and washed both towards white. Left out
     * while the eyes are drawn; the picture loses its bloom, not its depth.
     * Only a draw over the whole screen: TimeSplitters 2's handheld puts its
     * map (drawn into a corner, the whole screen copied) back as a 128x128
     * square from that copy, and left out the handheld showed whatever the
     * corner held before. */
    /* The VR menu's HIDE GUN PIECE test: one piece of one gun left out, to
     * name what the player sees out of place. */
    if (g_vr_layers && xbox_vr_eyes_now() && !g_2d_screen_space && vr_eyes_on_screen()) {
        int tag = xbox_vr_draw_tag();
        if (tag >= XBOX_VR_TAG_GUN_RIGHT && tag <= XBOX_VR_TAG_GUN_LEFT_PART &&
            vr_core_gun_piece_hidden(tag == XBOX_VR_TAG_GUN_LEFT || tag == XBOX_VR_TAG_GUN_LEFT_PART
                                     ? 0 : 1, (unsigned)g_device_state.vertex_shader,
                                     0u))
            return TRUE;
    }
    /* The VR menu's LIGHT GLOWS off: the glows of lights are not drawn. */
    if (g_vr_layers && xbox_vr_eyes_now() && g_2d_screen_space && p == XBOX_D3D8_2D_GLOW &&
        !vr_core_glows_on())
        return TRUE;
    if (g_vr_layers && xbox_vr_eyes_now() && vr_eyes_on_screen() && draw_reads_full_screen_copy() &&
        !(g_2d_screen_space && g_vr_2d_known && !g_vr_2d_full)) {
        static int said;
        if (!said++)
            fprintf(stderr, "[VR] the title's full-screen glow reads a copy of one eye; "
                    "left out in stereo\n");
        return TRUE;
    }

    /* Single-pass stereo: a sprite the title projected to the screen itself
     * whose corners land absurdly far off it (hundreds of millions of
     * pixels) is a point beside or at the camera put through the projection
     * -- one the title would have culled, but which a camera widened for the
     * headset lets through (TimeSplitters 2's snow: Siberia, the ice
     * arena). Drawn, it is a flat quad across the whole view of both eyes:
     * a white-out with additive blending. Left out. A HUD draw is never. */
    if (g_vr_layers && xbox_vr_eyes_now() && vr_eyes_on_screen() && g_2d_screen_space && !hud &&
        g_vr_2d_wild) {
        static int said;
        if (!said++)
            fprintf(stderr, "[VR] a screen-space sprite reaches far off the screen (a point beside "
                    "the camera, projected); such sprites are left out in stereo\n");
        return TRUE;
    }

    switch (g_vr_pass) {
    case XBOX_D3D8_VR_PASS_EYE:
        return vr_eyes_on_screen() && (hud || hidden);
    case XBOX_D3D8_VR_PASS_HUD:
        return g_cur_rt || !hud;
    case XBOX_D3D8_VR_PASS_SKIP:
        return TRUE;
    default:
        return hidden;
    }
}

/* Whether a screen-space draw's positions, in the title's own screen pixels,
 * reach more than eight screens' width or height off the screen: the mark
 * of a point at or beside the camera put through a projection. FALSE when
 * the positions cannot be read as pixels (a program that maps them). */
static BOOL vr_2d_wild(const void *vertices, UINT stride, UINT count)
{
    const unsigned char *p = (const unsigned char *)vertices;
    DWORD handle = g_device_state.vertex_shader;
    UINT offset = 0, i;
    float w = (float)d3d8_GetGuestWidth(), h = (float)d3d8_GetGuestHeight();
    float s, o, zlo = 3.4e38f, zhi = -3.4e38f;
    BOOL has_z;

    float xlo = 3.4e38f, xhi = -3.4e38f, ylo = 3.4e38f, yhi = -3.4e38f;

    g_vr_2d_depth_ok = FALSE;
    g_vr_2d_full = FALSE;
    g_vr_2d_known = FALSE;
    g_vr_2d_n = g_vr_2d_n_world = 0;
    g_vr_2d_zlo = g_vr_2d_zhi = 0.0f;
    if (!p || !stride || !count || w <= 0.0f || h <= 0.0f)
        return FALSE;
    if (d3d8_vsh_is_programmable(handle)) {
        int reg = d3d8_vsh_bound_pos_input();
        if (reg < 0 || !d3d8_vsh_bound_input_offset(reg, &offset) ||
            d3d8_vsh_bound_pos_map(&s, &o))
            return FALSE;
    } else if (!d3d8_fvf_transformed(handle)) {
        return FALSE;
    }
    if (offset + 2 * sizeof(float) > stride)
        return FALSE;
    has_z = offset + 3 * sizeof(float) <= stride;
    if (count > 8192)
        count = 8192;
    /* A program's screen-space depth is in the depth buffer's own units when
     * its screen-space transform scales z (TimeSplitters 2's 2D program: z
     * scale 16777215, D24): the shader divides it back, so compare in the
     * same 0..1 the world's depths are in. TimeSplitters 2's lights (the
     * points of 001C7EFF, at 1.58e7..1.67e7) failed the test below in those
     * units, went onto the HUD's plane, and followed the head. A depth past
     * 1.5 is taken as in those units, vertex by vertex. */
    {
        float sc[4] = { 1, 1, 1, 1 }, of[4] = { 0, 0, 0, 0 };
        int en = 0;
        UINT used = 0, world = 0, nearer = 0;
        float wlo = 3.4e38f, whi = -3.4e38f;
        /* The extent of the vertices at the world's depths alone. */
        float wxlo = 3.4e38f, wxhi = -3.4e38f, wylo = 3.4e38f, wyhi = -3.4e38f;

        if (has_z && d3d8_vsh_is_programmable(handle))
            d3d8_vsh_get_screenspace(sc, of, &en);
        for (i = 0; i < count; i++) {
            float xyz[3] = { 0, 0, 0 };
            memcpy(xyz, p + (size_t)i * stride + offset, (has_z ? 3 : 2) * sizeof(float));
            if (!(xyz[0] > -8.0f * w && xyz[0] < 9.0f * w && xyz[1] > -8.0f * h && xyz[1] < 9.0f * h))
                return TRUE;            /* NaN too */
            /* An all-zero vertex is dropped by the shader (a particle batch's
             * unused slots: TimeSplitters 2's fire): it says nothing of where
             * the draw is or how deep. Counted, it made a batch of flames
             * "the whole screen" at depth 0 -- flat on the view, following
             * the head. */
            if (xyz[0] == 0.0f && xyz[1] == 0.0f && xyz[2] == 0.0f)
                continue;
            used++;
            if (en && sc[2] > 1.5f && xyz[2] > 1.5f)
                xyz[2] = (xyz[2] - of[2]) / sc[2];
            if (xyz[2] < zlo) zlo = xyz[2];
            if (xyz[2] > zhi) zhi = xyz[2];
            if (xyz[0] < xlo) xlo = xyz[0];
            if (xyz[0] > xhi) xhi = xyz[0];
            if (xyz[1] < ylo) ylo = xyz[1];
            if (xyz[1] > yhi) yhi = xyz[1];
            /* Depths the world's own lie in (VR_EYES_WORLD_2D): past the
             * near plane's (TimeSplitters 2's world writes from about
             * 0.0092) and short of the far one. A HUD at 0.001 is not. */
            if (xyz[2] > 0.0095f && xyz[2] < 1.0f) {
                world++;
                if (xyz[2] < wlo) wlo = xyz[2];
                if (xyz[2] > whi) whi = xyz[2];
                if (xyz[0] < wxlo) wxlo = xyz[0];
                if (xyz[0] > wxhi) wxhi = xyz[0];
                if (xyz[1] < wylo) wylo = xyz[1];
                if (xyz[1] > wyhi) wyhi = xyz[1];
            } else if (xyz[2] >= 0.0f && xyz[2] <= 0.0095f) {
                nearer++;               /* on the screen, nearer than the world: a HUD's, a gun's */
            }
            /* (else under 0, or 1 and over: no depth on the screen at all --
             * a sprite beside the camera, nearer than the near plane, or
             * past the far one. The title's own picture never shows it (it is
             * clipped), and it says nothing of what
             * the rest of its batch is.) */
        }
        g_vr_2d_n = used;
        g_vr_2d_n_world = world;
        g_vr_2d_zlo = used ? zlo : 0.0f;
        g_vr_2d_zhi = used ? zhi : 0.0f;
        if (!used)
            return FALSE;               /* nothing drawn: none of it is known */
        /* At the world's depths, most of it: more than half of the
         * vertices that have a depth on the screen (three in four until a
         * batch with a third of them nearer, 12 against 6, took
         * TimeSplitters 2's spilt whisky onto the HUD's plane with it; a
         * HUD's own batches have none there). Those that have none do
         * not count either way. They used to count against, so a batch of
         * flames with over a quarter of its sprites beside the camera --
         * torches to the player's left and right, where the title's
         * projection puts them at depths far below 0 (-79 seen) -- was not
         * the world's: the whole batch, the flames ahead too, was left flat
         * or on the HUD's plane and followed the head, even after the fix
         * for the batches of all-zero slots (a log's one such line: 546
         * vertices, 364 at the world's depths, z -79.14..0.96). Put back in
         * the world, a sprite beside the camera lands beside each eye, where
         * it is. */
        g_vr_2d_depth_ok = has_z && world > nearer;
        g_vr_2d_zmid = has_z ? (world ? (wlo + whi) * 0.5f : (zlo + zhi) * 0.5f) : 0.0f;
        g_vr_2d_zbox[0] = has_z ? (world ? wlo : zlo) : 0.0f;
        g_vr_2d_zbox[1] = has_z ? (world ? whi : zhi) : 0.0f;
        if (g_vr_2d_depth_ok && world < used) {
            /* The batch's place on the screen (its middle, for the muzzle's
             * test) is where its sprites at the world's depths are. */
            xlo = wxlo;
            xhi = wxhi;
            ylo = wylo;
            yhi = wyhi;
        }
    }
    g_vr_2d_full = xlo <= 0.02f * w && xhi >= 0.98f * w && ylo <= 0.02f * h && yhi >= 0.98f * h;
    g_vr_2d_known = TRUE;
    g_vr_2d_mid[0] = (xlo + xhi) / w - 1.0f;
    g_vr_2d_mid[1] = 1.0f - (ylo + yhi) / h;
    g_vr_2d_box[0] = 2.0f * xlo / w - 1.0f;
    g_vr_2d_box[1] = 1.0f - 2.0f * yhi / h;
    g_vr_2d_box[2] = 2.0f * xhi / w - 1.0f;
    g_vr_2d_box[3] = 1.0f - 2.0f * ylo / h;
    return FALSE;
}

/* ----------------------------------------------------------------
 * RECOMP_VR_DIAG: research, for problems seen only in a player's own
 * session on a headset (on Android put RECOMP_VR_DIAG=1 in recomp_env.txt).
 * It changes nothing that is drawn; it works without a headset too.
 *
 *   [VR-DIAG] frame  every frame, when it differs from the frame before:
 *                    the draws to the screen that cover it (a fade, a
 *                    flash, a glow), the draws that read a copy of it, how
 *                    many draws were left out, how many went offscreen, and
 *                    how many were the guns'. Stamped with the wall clock,
 *                    to be lined up with a recording of the session.
 *   [VR-DIAG] gun    one whole frame in every N (RECOMP_VR_DIAG=N, 1 for
 *                    120): each draw of a gun, with everything that decides
 *                    where the eyes put it -- program, constant groups, the
 *                    projection as read and as folded, the program's own
 *                    screen-space registers (c58/c59), the model-view and
 *                    bones, depth and cull state
 *   [VR-DIAG] 2d     in that frame, each screen-space draw: the title's
 *                    call site and placement, and its positions' ranges
 *                    (x, y, z, rhw) -- to tell a sprite the title projected
 *                    itself into the world from its HUD
 * ---------------------------------------------------------------- */
static int           g_vrdiag_every = -1;   /* frames between full frames, 0 off */
/* RECOMP_VR_DIAG_DUMP armed again for a new model, and the id its files
 * are named by (-1: none given). */
static int           g_vrdiag_rearm, g_vrdiag_dump_id = -1;

void xbox_D3D8VrDiagDumpArm(int id)
{
    static int seen[256];

    xbox_D3D8DeviceSync("a diagnostic dump armed");
    if (id < 0 || id >= 256 || seen[id])
        return;
    seen[id] = 1;
    g_vrdiag_dump_id = id;
    g_vrdiag_rearm = 1;
}
static int           g_vrdiag_full;         /* this frame is logged in full */
static unsigned long g_vrdiag_frame, g_vrdiag_draw;
static int           g_vrdiag_lines, g_vrdiag_summaries;
static int           g_vrdiag_cover, g_vrdiag_copies, g_vrdiag_skips, g_vrdiag_off, g_vrdiag_guns;
static uint32_t      g_vrdiag_sig, g_vrdiag_last_sig = 0xFFFFFFFFu;
static char          g_vrdiag_what[512];

static int vr_diag_on(void)
{
    if (g_vrdiag_every < 0) {
        const char *v = getenv("RECOMP_VR_DIAG");

        g_vrdiag_every = 0;
        if (v && *v && strcmp(v, "0") != 0) {
            g_vrdiag_every = atoi(v) > 1 ? atoi(v) : 120;
            fprintf(stderr, "[VR-DIAG] on: a summary line when a frame changes, every "
                    "draw of one frame in %d\n", g_vrdiag_every);
        }
    }
    return g_vrdiag_every > 0;
}

static const char *vr_diag_clock(void)
{
    static char buf[16];
    time_t t = time(NULL);
    struct tm *tm = localtime(&t);

    if (tm)
        snprintf(buf, sizeof buf, "%02d:%02d:%02d", tm->tm_hour, tm->tm_min, tm->tm_sec);
    else
        snprintf(buf, sizeof buf, "--:--:--");
    return buf;
}

static void vr_diag_mix(uint32_t v)
{
    g_vrdiag_sig = (g_vrdiag_sig ^ v) * 16777619u;
}

static void vr_diag_frame(void)
{
    if (!vr_diag_on())
        return;
    if (g_vrdiag_sig != g_vrdiag_last_sig) {
        /* At most 30 a second: a flash lasts a few frames, so it shows. */
        if (g_vrdiag_summaries < 30)
            fprintf(stderr, "[VR-DIAG] %s frame %lu: eyes %d, %lu draws; covering the screen %d%s; "
                    "reading a copy of it %d; left out %d; offscreen %d; gun %d\n",
                    vr_diag_clock(), g_vrdiag_frame, xbox_vr_eyes_now(), g_vrdiag_draw,
                    g_vrdiag_cover, g_vrdiag_what, g_vrdiag_copies, g_vrdiag_skips,
                    g_vrdiag_off, g_vrdiag_guns);
        g_vrdiag_summaries++;
        g_vrdiag_last_sig = g_vrdiag_sig;
    }
    g_vrdiag_frame++;
    if (g_vrdiag_frame % 60 == 0)
        g_vrdiag_summaries = 0;
    g_vrdiag_full = g_vrdiag_frame % (unsigned long)g_vrdiag_every == 0;
    if (g_vrdiag_full)
        fprintf(stderr, "[VR-DIAG] %s frame %lu, every draw (eyes %d, mode %d)\n",
                vr_diag_clock(), g_vrdiag_frame, xbox_vr_eyes_now(), xbox_vr_mode());
    g_vrdiag_lines = 0;
    g_vrdiag_draw = 0;
    g_vrdiag_cover = g_vrdiag_copies = g_vrdiag_skips = g_vrdiag_off = g_vrdiag_guns = 0;
    g_vrdiag_sig = 2166136261u;
    g_vrdiag_what[0] = '\0';
}

/* The positions of a draw's vertices, as handed to it: min and max of each
 * of the four floats at the position's offset (fewer when the vertex is
 * shorter). FALSE when the offset is not known. */
static BOOL vr_diag_positions(const void *vertices, UINT stride, UINT count,
                              float lo[4], float hi[4], int *comps)
{
    const unsigned char *p = (const unsigned char *)vertices;
    DWORD handle = g_device_state.vertex_shader;
    UINT offset = 0, i;
    int k, n;

    if (!p || !stride || !count)
        return FALSE;
    if (d3d8_vsh_is_programmable(handle)) {
        int reg = d3d8_vsh_bound_pos_input();
        if (reg < 0 || !d3d8_vsh_bound_input_offset(reg, &offset))
            return FALSE;
    } else if (!d3d8_fvf_transformed(handle)) {
        return FALSE;
    }
    n = (int)((stride - (offset < stride ? offset : stride)) / sizeof(float));
    if (n > 4)
        n = 4;
    if (n < 2)
        return FALSE;
    if (count > 4096)
        count = 4096;
    for (k = 0; k < 4; k++) {
        lo[k] = 3.4e38f;
        hi[k] = -3.4e38f;
    }
    for (i = 0; i < count; i++)
        for (k = 0; k < n; k++) {
            float f;
            memcpy(&f, p + (size_t)i * stride + offset + 4u * (UINT)k, sizeof f);
            if (f < lo[k]) lo[k] = f;
            if (f > hi[k]) hi[k] = f;
        }
    *comps = n;
    return TRUE;
}

static void vr_diag_rows(const char *name, int first, int count)
{
    float c[4 * 8];
    int r;

    if (count > 8)
        count = 8;
    d3d8_vsh_diag_constants(first, count, c);
    for (r = 0; r < count; r++)
        fprintf(stderr, "[VR-DIAG]     %s c%d % .5g % .5g % .5g % .5g\n", name, first + r,
                (double)c[4 * r], (double)c[4 * r + 1], (double)c[4 * r + 2], (double)c[4 * r + 3]);
}

#define VRD_RS(i) ((unsigned)(rs ? rs[i] : 0u))
static void vr_diag_draw(const void *vertices, UINT stride, UINT count, BOOL skipped)
{
    const DWORD *rs;
    int tag, s, copy = 0, copy_full = 0;

    if (!vr_diag_on())
        return;
    g_vrdiag_draw++;
    for (s = 0; s < 4; s++) {
        IDirect3DBaseTexture8 *tex = d3d8_GetStageTexture((DWORD)s);
        if (tex && IDirect3DBaseTexture8_GetType(tex) == D3DRTYPE_TEXTURE &&
            ((D3D8Texture *)tex)->screen_copy) {
            copy = 1;
            copy_full |= ((D3D8Texture *)tex)->screen_copy_full ? 1 : 0;
        }
    }
    if (g_cur_rt) {
        g_vrdiag_off++;
        return;
    }
    rs = d3d8_GetRenderStates();
    tag = xbox_vr_draw_tag();
    if (tag == XBOX_VR_TAG_GUN_LEFT_PART)  tag = XBOX_VR_TAG_GUN_LEFT;   /* a part is its gun's */
    if (tag == XBOX_VR_TAG_GUN_RIGHT_PART) tag = XBOX_VR_TAG_GUN_RIGHT;
    if (skipped) {
        g_vrdiag_skips++;
        vr_diag_mix(0x51u);
    }
    if (copy) {
        g_vrdiag_copies++;
        vr_diag_mix(0xC0u + (uint32_t)copy_full);
    }
    if (tag == XBOX_VR_TAG_GUN_LEFT || tag == XBOX_VR_TAG_GUN_RIGHT)
        g_vrdiag_guns++;
    if (g_2d_screen_space) {
        UINT gw = d3d8_GetGuestWidth();
        float lo, hi;

        if (gw && draw_extent(vertices, stride, count, &lo, &hi) &&
            lo <= 0.5f + 0.05f * (float)gw && hi >= (float)gw * 0.95f - 0.5f) {
            size_t len = strlen(g_vrdiag_what);

            g_vrdiag_cover++;
            vr_diag_mix(g_2d_tag);
            vr_diag_mix((VRD_RS(D3DRS_SRCBLEND) << 8) ^ VRD_RS(D3DRS_DESTBLEND));
            if (len + 48 < sizeof g_vrdiag_what)
                snprintf(g_vrdiag_what + len, sizeof g_vrdiag_what - len,
                         " [site %08X place %d blend %u %u/%u%s%s]", g_2d_tag, g_2d_placement,
                         VRD_RS(D3DRS_ALPHABLENDENABLE), VRD_RS(D3DRS_SRCBLEND),
                         VRD_RS(D3DRS_DESTBLEND), copy ? " copy" : "",
                         skipped ? " left out" : "");
        }
    }
    if (!g_vrdiag_full || g_vrdiag_lines >= 400)
        return;

    /* A 3D draw of the world whose model sits within a unit of the camera:
     * what a first-person gun's parts drawn apart from the gun look like. */
    if (tag == XBOX_VR_TAG_WORLD && !g_2d_screen_space && d3d8_shaders_draw_is_program()) {
        float proj[16], mv[16];
        int has_mv = 0;

        if (d3d8_vsh_bound_projection_rows(proj, mv, &has_mv) && has_mv) {
            float tx = mv[3], ty = mv[7], tz = mv[11];
            if (tx * tx + ty * ty + tz * tz < 1.0f) {
                fprintf(stderr, "[VR-DIAG] near world draw %lu: prog %08X n %u at %.3f %.3f %.3f "
                        "z %u/%u/%u blend %u %u/%u\n", g_vrdiag_draw,
                        (unsigned)g_device_state.vertex_shader, count, tx, ty, tz,
                        VRD_RS(D3DRS_ZENABLE), VRD_RS(D3DRS_ZWRITEENABLE), VRD_RS(D3DRS_ZFUNC),
                        VRD_RS(D3DRS_ALPHABLENDENABLE), VRD_RS(D3DRS_SRCBLEND),
                        VRD_RS(D3DRS_DESTBLEND));
                g_vrdiag_lines++;
            }
        }
    }

    if (tag == XBOX_VR_TAG_GUN_LEFT || tag == XBOX_VR_TAG_GUN_RIGHT) {
        float proj[16], mv[16];
        int has_mv = 0, preg = d3d8_vsh_diag_proj_reg(), ss_on = 0, r;
        uint32_t groups = d3d8_vsh_bound_reads(0, 96);
        float sc[4], so[4];

        d3d8_vsh_get_screenspace(sc, so, &ss_on);
        fprintf(stderr, "[VR-DIAG] gun %s draw %lu: prog %08X proj c%d groups %06X indexed %d "
                "fold %d wbuf %d n %u skip %d z %u/%u/%u cull %u blend %u %u/%u copy %d\n",
                tag == XBOX_VR_TAG_GUN_LEFT ? "left" : "right", g_vrdiag_draw,
                (unsigned)g_device_state.vertex_shader, preg, groups, d3d8_vsh_diag_indexed(),
                ss_on && (d3d8_vsh_bound_reads(56, 4) & 1u), d3d8_vsh_diag_w_buffer(), count,
                skipped, VRD_RS(D3DRS_ZENABLE), VRD_RS(D3DRS_ZWRITEENABLE),
                VRD_RS(D3DRS_ZFUNC), VRD_RS(D3DRS_CULLMODE),
                VRD_RS(D3DRS_ALPHABLENDENABLE), VRD_RS(D3DRS_SRCBLEND),
                VRD_RS(D3DRS_DESTBLEND), copy);
        vr_diag_rows("screen", 58, 2);
        if (preg >= 0)
            vr_diag_rows("proj", preg, 4);
        if (d3d8_shaders_draw_is_program() && d3d8_vsh_bound_projection_rows(proj, mv, &has_mv)) {
            for (r = 0; r < 4; r++)
                fprintf(stderr, "[VR-DIAG]     folded r%d % .6g % .6g % .6g % .6g\n", r,
                        (double)proj[4 * r], (double)proj[4 * r + 1], (double)proj[4 * r + 2],
                        (double)proj[4 * r + 3]);
        }
        vr_diag_rows("mv", 64, 4);
        if (groups & ((1u << 17) | (1u << 18)))
            vr_diag_rows("bone", 68, 8);
        /* The low registers a program reads (TimeSplitters 2's gun program
         * reads c0-c11): per-part matrices, or lights. */
        for (r = 0; r < 4; r++)
            if (groups & (1u << r))
                vr_diag_rows("low", 4 * r, 4);
        g_vrdiag_lines += 28;
        /* RECOMP_VR_DIAG_DUMP=<folder> (desktop research): the draw's
         * vertices as handed to it, for the first three logged frames, one
         * file a draw: "GUND", stride, count, tag, each input register's
         * offset (-1 none), c64-c67, then the vertex bytes. The title may
         * arm it again for each new model (xbox_D3D8VrDiagDumpArm). */
        {
            static const char *dir;
            static int dir_read, frames_dumped;
            static unsigned long last_frame = (unsigned long)-1, after;
            const char *e;

            if (g_vrdiag_rearm) {
                g_vrdiag_rearm = 0;
                frames_dumped = 0;
                after = 0;
            }

            if (!dir_read) {
                dir_read = 1;
                e = getenv("RECOMP_VR_DIAG_DUMP");
                dir = e && *e ? e : NULL;
                /* RECOMP_VR_DIAG_DUMP_AFTER=<frame>: not before that frame (a gun
                 * picked up later in the level). */
                e = getenv("RECOMP_VR_DIAG_DUMP_AFTER");
                after = e && *e ? strtoul(e, NULL, 0) : 0;
            }
            if (dir && vertices && stride && count && frames_dumped <= 3 && g_vrdiag_frame >= after) {
                if (last_frame != g_vrdiag_frame) {
                    last_frame = g_vrdiag_frame;
                    frames_dumped++;
                }
                if (frames_dumped <= 3) {
                    char path[1024];
                    FILE *f;

                    if (g_vrdiag_dump_id >= 0)
                        snprintf(path, sizeof path, "%s/gun_w%d_f%lu_d%lu.bin", dir,
                                 g_vrdiag_dump_id, g_vrdiag_frame, g_vrdiag_draw);
                    else
                        snprintf(path, sizeof path, "%s/gun_f%lu_d%lu.bin", dir, g_vrdiag_frame,
                                 g_vrdiag_draw);
                    if ((f = fopen(path, "wb")) != NULL) {
                        int32_t hdr[3 + 16];
                        float m[16];
                        UINT off;

                        hdr[0] = (int32_t)stride;
                        hdr[1] = (int32_t)count;
                        hdr[2] = tag;
                        for (r = 0; r < 16; r++)
                            hdr[3 + r] = d3d8_vsh_bound_input_offset(r, &off) ? (int32_t)off : -1;
                        d3d8_vsh_diag_constants(64, 4, m);
                        fwrite("GUND", 1, 4, f);
                        fwrite(hdr, sizeof hdr, 1, f);
                        fwrite(m, sizeof m, 1, f);
                        fwrite(vertices, stride, count, f);
                        fclose(f);
                    }
                }
            }
        }
        return;
    }
    /* A 3D draw the eyes cannot place: a program with no projection
     * register, or fixed function whose projection is not a perspective
     * one (the title folded it into another matrix). Drawn the same in
     * both eyes, so it sits on the head. */
    if (!g_2d_screen_space) {
        float proj[16], mv[16];
        int has_mv = 0;

        if (d3d8_shaders_draw_is_program()) {
            if (!d3d8_vsh_bound_projection_rows(proj, mv, &has_mv)) {
                fprintf(stderr, "[VR-DIAG] same in both eyes draw %lu: program %08X groups %06X "
                        "n %u skip %d z %u/%u/%u blend %u %u/%u copy %d\n", g_vrdiag_draw,
                        (unsigned)g_device_state.vertex_shader, d3d8_vsh_bound_reads(0, 96),
                        count, skipped, VRD_RS(D3DRS_ZENABLE), VRD_RS(D3DRS_ZWRITEENABLE),
                        VRD_RS(D3DRS_ZFUNC), VRD_RS(D3DRS_ALPHABLENDENABLE),
                        VRD_RS(D3DRS_SRCBLEND), VRD_RS(D3DRS_DESTBLEND), copy);
                g_vrdiag_lines++;
            }
        } else {
            const float *w = (const float *)&g_device_state.transforms[D3DTS_WORLD];
            const float *v = (const float *)&g_device_state.transforms[D3DTS_VIEW];
            const float *p = (const float *)&g_device_state.transforms[D3DTS_PROJECTION];

            if (!(p[11] != 0.0f && p[15] == 0.0f)) {
                fprintf(stderr, "[VR-DIAG] same in both eyes draw %lu: fixed function %08X n %u "
                        "skip %d z %u/%u/%u blend %u %u/%u copy %d; world col3 % .4g % .4g % .4g % .4g "
                        "row3 % .4g % .4g % .4g % .4g; view row3 % .4g % .4g % .4g; proj diag % .4g % .4g "
                        "% .4g % .4g\n", g_vrdiag_draw, (unsigned)g_device_state.vertex_shader, count,
                        skipped, VRD_RS(D3DRS_ZENABLE), VRD_RS(D3DRS_ZWRITEENABLE),
                        VRD_RS(D3DRS_ZFUNC), VRD_RS(D3DRS_ALPHABLENDENABLE),
                        VRD_RS(D3DRS_SRCBLEND), VRD_RS(D3DRS_DESTBLEND), copy,
                        (double)w[3], (double)w[7], (double)w[11], (double)w[15],
                        (double)w[12], (double)w[13], (double)w[14], (double)w[15],
                        (double)v[12], (double)v[13], (double)v[14],
                        (double)p[0], (double)p[5], (double)p[10], (double)p[15]);
                g_vrdiag_lines++;
            }
        }
        return;
    }
    {
        float lo[4], hi[4];
        int n = 0;
        BOOL have = vr_diag_positions(vertices, stride, count, lo, hi, &n);

        fprintf(stderr, "[VR-DIAG] 2d draw %lu: site %08X place %d prog %08X n %u stride %u "
                "skip %d z %u/%u/%u blend %u %u/%u copy %d/%d",
                g_vrdiag_draw, g_2d_tag, g_2d_placement, (unsigned)g_device_state.vertex_shader,
                count, stride, skipped, VRD_RS(D3DRS_ZENABLE),
                VRD_RS(D3DRS_ZWRITEENABLE), VRD_RS(D3DRS_ZFUNC),
                VRD_RS(D3DRS_ALPHABLENDENABLE), VRD_RS(D3DRS_SRCBLEND),
                VRD_RS(D3DRS_DESTBLEND), copy, copy_full);
        if (have) {
            int k;
            for (k = 0; k < n; k++)
                fprintf(stderr, " %c %.6g..%.6g", "xyzw"[k], (double)lo[k], (double)hi[k]);
        }
        fputc('\n', stderr);
        g_vrdiag_lines++;
    }
}
#undef VRD_RS

BOOL xbox_D3D8VrTargetBegin(int slot)
{
    D3D8DeviceState *s = &g_device_state;

    if (slot < 0 || slot >= XBOX_D3D8_VR_SLOTS || g_vr_slot >= 0 || g_interp_on ||
        !rhi_device_ready() || !s->rhi_scene_image)
        return FALSE;
    if (g_vr_t[slot].img && (g_vr_t[slot].w != s->width || g_vr_t[slot].h != s->height))
        vr_slot_destroy(slot);
    if (!g_vr_t[slot].img) {
        RhiImageDesc sd;

        memset(&sd, 0, sizeof sd);
        sd.type = RHI_IMAGE_2D;
        sd.width = s->width;
        sd.height = s->height;
        sd.depth = 1;
        sd.mip_levels = 1;
        sd.format = RHI_FORMAT_R8G8B8A8_UNORM;
        sd.samples = 1;
        sd.usage = RHI_USAGE_DEFAULT;
        sd.bind = RHI_BIND_RENDER_TARGET | RHI_BIND_SAMPLED;
        g_vr_t[slot].img = rhi_image_create(&sd, NULL);
        if (g_vr_t[slot].img)
            g_vr_t[slot].rtv = rhi_view_create(g_vr_t[slot].img, RHI_VIEW_RENDER_TARGET, NULL);
        if (g_vr_t[slot].rtv)
            g_vr_t[slot].srv = rhi_view_create(g_vr_t[slot].img, RHI_VIEW_SAMPLED, NULL);
        if (!g_vr_t[slot].srv) {
            vr_slot_destroy(slot);
            return FALSE;
        }
        g_vr_t[slot].w = s->width;
        g_vr_t[slot].h = s->height;
    }
    vr_slot_swap(slot);
    g_vr_slot = slot;
    return TRUE;
}

void xbox_D3D8VrTargetEnd(void)
{
    if (g_vr_slot < 0)
        return;
    vr_slot_swap(g_vr_slot);
    g_vr_slot = -1;
}

struct RhiView *xbox_D3D8VrSceneView(UINT *w, UINT *h)
{
    D3D8DeviceState *s = &g_device_state;

    if (w) *w = s->width;
    if (h) *h = s->height;
    return s->rhi_scene_srv;
}

void xbox_D3D8VrClearScene(void)
{
    static const float clear[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

    if (g_device_state.rhi_default_rtv)
        rhi_clear_color(g_device_state.rhi_default_rtv, clear);
}

/* ================================================================
 * Vtable
 * ================================================================ */

static const IDirect3DDevice8Vtbl g_device_vtbl = {
    dev_QueryInterface,
    dev_AddRef,
    dev_Release,
    dev_GetDirect3D,
    dev_GetDeviceCaps,
    dev_GetDisplayMode,
    dev_GetCreationParameters,
    dev_Reset,
    dev_Present,
    dev_GetBackBuffer,
    dev_BeginScene,
    dev_EndScene,
    dev_Clear,
    dev_SetTransform,
    dev_GetTransform,
    dev_SetRenderState,
    dev_GetRenderState,
    dev_SetTextureStageState,
    dev_GetTextureStageState,
    dev_SetTexture,
    dev_GetTexture,
    dev_SetStreamSource,
    dev_GetStreamSource,
    dev_SetIndices,
    dev_GetIndices,
    dev_DrawPrimitive,
    dev_DrawIndexedPrimitive,
    dev_DrawPrimitiveUP,
    dev_DrawIndexedPrimitiveUP,
    dev_CreateTexture,
    dev_CreateVertexBuffer,
    dev_CreateIndexBuffer,
    dev_CreateRenderTarget,
    dev_CreateDepthStencilSurface,
    dev_SetRenderTarget,
    dev_GetRenderTarget,
    dev_GetDepthStencilSurface,
    dev_SetViewport,
    dev_GetViewport,
    dev_SetMaterial,
    dev_GetMaterial,
    dev_SetLight,
    dev_GetLight,
    dev_LightEnable,
    dev_SetVertexShader,
    dev_GetVertexShader,
    dev_SetVertexShaderConstant,
    dev_SetPixelShader,
    dev_GetPixelShader,
    dev_SetPixelShaderConstant,
    dev_SetGammaRamp,
    dev_GetGammaRamp,
    dev_SetPalette,
    dev_BeginPush,
    dev_EndPush,
    dev_Swap,
    /* Extensions appended by xboxrecomp (slots after the historical ones) */
    dev_CreateImageSurface,
    dev_CreateCubeTexture,
    dev_CreateVolumeTexture,
};

/* ================================================================
 * Public API
 * ================================================================ */

IDirect3DDevice8 *xbox_GetD3DDevice(void)
{
    return g_device_initialized ? &g_device : NULL;
}

/* ================================================================
 * IDirect3D8 factory implementation
 * ================================================================ */

static IDirect3D8 g_d3d8;
static LONG g_d3d8_ref = 0;

static HRESULT __stdcall d3d8_QueryInterface(IDirect3D8 *self, const IID *riid, void **ppv)
{
    (void)self; (void)riid; (void)ppv;
    return E_NOINTERFACE;
}

static ULONG __stdcall d3d8_AddRef(IDirect3D8 *self)
{
    (void)self;
    return (ULONG)InterlockedIncrement(&g_d3d8_ref);
}

static ULONG __stdcall d3d8_Release(IDirect3D8 *self)
{
    (void)self;
    return (ULONG)InterlockedDecrement(&g_d3d8_ref);
}

static HRESULT __stdcall d3d8_CreateDevice(IDirect3D8 *self, UINT Adapter, DWORD DeviceType, HWND hFocusWindow, DWORD BehaviorFlags, D3DPRESENT_PARAMETERS *pPP, IDirect3DDevice8 **ppDevice)
{
    (void)self; (void)Adapter; (void)DeviceType; (void)BehaviorFlags;
    HRESULT hr;

    if (!pPP || !ppDevice) return E_INVALIDARG;

    memset(&g_device_state, 0, sizeof(g_device_state));
    g_device_state.ref_count = 1;

    if (!pPP->hDeviceWindow) pPP->hDeviceWindow = hFocusWindow;

    hr = create_device_and_swap_chain(&g_device_state, pPP);
    if (FAILED(hr)) return hr;

    hr = create_render_targets(&g_device_state);
    if (FAILED(hr)) return hr;

    /* The device's own depth buffer, bound as the current depth surface.
     * Anything a previous device left behind goes first. */
    if (g_cur_rt) { IDirect3DSurface8_Release(&g_cur_rt->iface); g_cur_rt = NULL; }
    if (g_cur_ds) { IDirect3DSurface8_Release(&g_cur_ds->iface); g_cur_ds = NULL; }
    if (g_auto_ds) { IDirect3DSurface8_Release(&g_auto_ds->iface); g_auto_ds = NULL; }
    g_auto_ds = (D3D8Surface *)d3d8_surface_create(g_device_state.depth_image, 0, 0,
                                                   g_device_state.width,
                                                   g_device_state.height,
                                                   D3DFMT_D24S8, D3DPOOL_DEFAULT,
                                                   D3DUSAGE_DEPTHSTENCIL,
                                                   D3DMULTISAMPLE_NONE, NULL, 0);
    if (!g_auto_ds || !g_auto_ds->dsv) {
        fprintf(stderr, "D3D8: device depth surface could not be wrapped\n");
        if (g_auto_ds) { IDirect3DSurface8_Release(&g_auto_ds->iface); g_auto_ds = NULL; }
        return E_FAIL;
    }
    /* Single pass in VR: the device's depth is two layers, and its surface's
     * view is of one (d3d8_surface_create views a layer of an array). The
     * title binds the device's depth through this surface, so it must be
     * both layers, or the scene would be drawn without multiview. */
    if (g_vr_layers) {
        RhiView *both = rhi_view_create(g_device_state.depth_image, RHI_VIEW_DEPTH,
                                        vr_layers_desc(RHI_FORMAT_D24_UNORM_S8_UINT));
        if (both) {
            rhi_view_destroy(g_auto_ds->dsv);
            g_auto_ds->dsv = both;
        }
    }
    g_cur_ds = g_auto_ds;
    IDirect3DSurface8_AddRef(&g_auto_ds->iface);
    rhi_set_render_target(g_device_state.rhi_default_rtv, g_auto_ds->dsv);

    d3d8_init_default_states(&g_device_state);

    /* Set the initial viewport (no backend guesses one) */
    {
        RhiViewport vp;
        vp.x = 0.0f;
        vp.y = 0.0f;
        vp.width = (float)g_device_state.width;
        vp.height = (float)g_device_state.height;
        vp.min_depth = 0.0f;
        vp.max_depth = 1.0f;
        rhi_set_viewports(1, &vp);
    }

    /* Initialize shader and state subsystems */
    hr = d3d8_shaders_init();
    if (FAILED(hr)) {
        fprintf(stderr, "D3D8: Shader init failed: 0x%08lX\n", (unsigned long)(uint32_t)hr);
        return hr;
    }

    hr = d3d8_states_init();
    if (FAILED(hr)) {
        fprintf(stderr, "D3D8: State init failed: 0x%08lX\n", (unsigned long)(uint32_t)hr);
        return hr;
    }

    hr = d3d8_combiners_init();
    if (FAILED(hr)) {
        fprintf(stderr, "D3D8: Combiner init failed: 0x%08lX\n", (unsigned long)(uint32_t)hr);
        /* Non-fatal: fall back to fixed-function pixel shaders */
    }

    hr = d3d8_vsh_init();
    if (FAILED(hr)) {
        fprintf(stderr, "D3D8: VSH init failed: 0x%08lX\n", (unsigned long)(uint32_t)hr);
        /* Non-fatal: fall back to FVF vertex shaders */
    }

    g_device.lpVtbl = &g_device_vtbl;
    g_device_initialized = TRUE;

    *ppDevice = &g_device;
    fprintf(stderr, "D3D8: Device created (%ux%u)\n", g_device_state.width, g_device_state.height);
    return S_OK;
}

static const IDirect3D8Vtbl g_d3d8_vtbl = {
    d3d8_QueryInterface,
    d3d8_AddRef,
    d3d8_Release,
    d3d8_CreateDevice,
};

IDirect3D8 *xbox_Direct3DCreate8(UINT SDKVersion)
{
    (void)SDKVersion;
    g_d3d8.lpVtbl = &g_d3d8_vtbl;
    g_d3d8_ref = 1;
    return &g_d3d8;
}
