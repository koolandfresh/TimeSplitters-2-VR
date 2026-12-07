/*
 * d3d8_display.c -- how big the host renders, and the resolve that puts
 * that image on the screen. See d3d8_display.h for why this works at all.
 *
 * The resolve is a box filter: at scale N every output pixel averages the
 * NxN scene pixels it was rasterised from, which is ordered-grid
 * supersampling and antialiases everything the scene contains --
 * geometry edges, alpha-tested cutouts and the title's own 2D layer
 * alike. The tap count is baked into the shader at compile time rather
 * than read from a constant, so the loop unrolls; the scale is fixed for
 * the life of the process, so there is nothing to recompile for.
 */
#include "d3d8_display.h"
#include "recomp_config.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define D3D8_DISPLAY_MAX_SCALE 8

/* ================================================================
 * Policy
 * ================================================================ */

static D3D8DisplayPolicy g_policy;
static int               g_policy_read;

const D3D8DisplayPolicy *d3d8_display_policy(void)
{
    if (!g_policy_read) {
        const char *v = recomp_config_lookup("RECOMP_RES_SCALE", "resolution_scale");
        long n = 1;


        g_policy_read = 1;
        g_policy.scale = 1;

        if (v && *v) {
            char *endp = NULL;
            n = strtol(v, &endp, 10);
            if (endp == v || (endp && *endp) || n < 1 || n > D3D8_DISPLAY_MAX_SCALE) {
                fprintf(stderr, "D3D8 display: RECOMP_RES_SCALE=%s is not a whole "
                        "number from 1 to %d; rendering at the guest's own size\n",
                        v, D3D8_DISPLAY_MAX_SCALE);
                n = 1;
            }
            g_policy.scale = (UINT)n;
        }

        g_policy.anisotropy = 1;
        v = recomp_config_lookup("RECOMP_ANISO", "anisotropy");
        if (v && *v) {
            long a = strtol(v, NULL, 10);

            if (a < 1 || a > 16) {
                fprintf(stderr, "D3D8 display: RECOMP_ANISO=%s is not a whole number "
                        "from 1 to 16; leaving the title's own filtering\n", v);
                a = 1;
            }
            g_policy.anisotropy = (UINT)a;
        }

        if (g_policy.scale > 1)
            fprintf(stderr, "D3D8 display: supersampling %ux, box filtered at present\n",
                    g_policy.scale);
        g_policy.widescreen = recomp_config_bool("RECOMP_WIDESCREEN", "widescreen", 0);

        v = recomp_config_lookup("RECOMP_WIDESCREEN_2D", "widescreen_2d");
        /* auto -- what a new settings file says -- is the title's own
         * default: centre where its project declared CENTRE_2D. */
        g_policy.centre_2d = (v && (strcmp(v, "centre") == 0 || strcmp(v, "center") == 0)) ||
                             ((!v || !*v || strcmp(v, "auto") == 0) &&
                              recomp_widescreen_title_centre_2d());
        if (v && *v && !g_policy.centre_2d && strcmp(v, "auto") != 0)
            fprintf(stderr, "D3D8 display: RECOMP_WIDESCREEN_2D=%s is neither auto nor "
                    "centre; using auto\n", v);

        if (g_policy.widescreen) {
            /* What else widescreen takes for this title is resolved beside
             * the settings (recomp_widescreen_resolve); said here because
             * a stretched picture is the first thing anyone asks about.
             * As known now: a title that widens its own camera says so
             * later, at its first camera (xbox_D3D8ClaimHorPlus). */
            RecompWidescreen w;
            const char *what;

            recomp_widescreen_resolve(&w);
            if (w.hor_plus_named)
                what = w.hor_plus != 1.0
                     ? "hor_plus is set, so the camera is widened by that."
                     : "hor_plus is set to leave the camera alone, so a title with no "
                       "16:9 mode of its own will look stretched.";
            else if (w.mode == RECOMP_WIDE_HOR_PLUS)
                what = "This title has no 16:9 mode of its own, so its camera is "
                       "widened to match (Hor+).";
            else if (w.mode == RECOMP_WIDE_NATIVE)
                what = "This title has a 16:9 mode of its own.";
            else
                what = "Nothing has said whether this title has a 16:9 mode of its own: "
                       "one without draws 4:3 and will look stretched until its project "
                       "says so (recomp_title_widescreen) or hor_plus is set.";
            fprintf(stderr, "D3D8 display: widescreen, so the title's frame is presented "
                    "at 16:9. %s%s\n", what,
                    g_policy.centre_2d ? " All 2D but whole-screen passes is kept at 4:3."
                                       : "");
        }
        if (g_policy.anisotropy > 1)
            fprintf(stderr, "D3D8 display: anisotropic filtering forced to %ux where the "
                    "title filters linearly\n", g_policy.anisotropy);
    }
    return &g_policy;
}

void xbox_D3D8SetAnisotropy(UINT n)
{
    d3d8_display_policy();
    if (n < 1) n = 1;
    if (n > 16) n = 16;
    if (g_policy.anisotropy != n)
        fprintf(stderr, "D3D8 display: anisotropic filtering %ux\n", n);
    g_policy.anisotropy = n;
}

/* Widescreen by screen. A 4:3-only title that has been widened can have
 * screens that should not be: TimeSplitters 2's front end is laid out
 * for 4:3 and mixes 3D backdrops with 2D panels, so neither stretching
 * it nor squeezing its 2D leaves it right, while its levels are fine at
 * 16:9. The title project knows which screen it is on and says so between
 * frames; the frames it calls 4:3 are shown between bars, their 2D left
 * alone. */
static int      g_title_narrow;
static int      g_title_said, g_last_wide = -1;
static unsigned g_frames;
/* What the title last said, kept apart from the frame-by-frame answer so the
 * automatic one (xbox_D3D8SetWideFramesAuto) can narrow a frame further but
 * never widen one the title called 4:3. Turok: Evolution needs both: its front
 * end is a 3D stage built for 4:3, which only the title can recognise, and
 * its movies are frames with no 3D at all. */
static int      g_title_says_narrow;

static void wide_frames_run(const void *arg)
{
    g_title_said = 1;
    g_title_says_narrow = *(const BOOL *)arg ? 0 : 1;
    g_title_narrow = g_title_says_narrow;
}

void xbox_D3D8SetWideFrames(BOOL wide)
{
    xbox_D3D8DeviceRun(wide_frames_run, &wide, sizeof wide);   /* in turn with the draws */
}

int d3d8_display_wide_now(void)
{
    return d3d8_display_policy()->widescreen && !g_title_narrow;
}

/* Widescreen by what a frame draws (xbox_D3D8SetWideFramesAuto): whether
 * the frame in hand has drawn anything in perspective onto the screen. */
static int g_auto_wide, g_frame_drew_3d;

void xbox_D3D8SetWideFramesAuto(BOOL on)
{
    g_auto_wide = on ? 1 : 0;
}

void d3d8_display_note_3d_draw(void)
{
    g_frame_drew_3d = 1;
}

void d3d8_display_frame_done(void)
{
    int wide = d3d8_display_wide_now();

    g_frames++;
    if (g_title_said && d3d8_display_policy()->widescreen && wide != g_last_wide) {
        fprintf(stderr, "D3D8 display: frame %u on at %s\n", g_frames,
                wide ? "16:9" : "4:3");
        g_last_wide = wide;
    }
    /* The next frame takes the shape this one called for. A frame's draws
     * are not all in when it starts, and a screen lasts many frames, so the
     * cost is one frame at each change. */
    if (g_auto_wide) {
        g_title_said = 1;
        g_title_narrow = g_frame_drew_3d && !g_title_says_narrow ? 0 : 1;
    }
    g_frame_drew_3d = 0;
}

/* VR (src/vr): the scene is drawn at an eye's own size and shape, so an
 * eye's image is drawn once at the headset's resolution instead of a 4:3
 * picture stretched onto it. The renderer scales the title's pixels to
 * the scene per axis (rt_scale_x/y), so any shape works. */
static UINT g_vr_scene_w, g_vr_scene_h;

void xbox_D3D8VrSceneSize(UINT w, UINT h)
{
    g_vr_scene_w = w;
    g_vr_scene_h = h;
}

void d3d8_display_scene_size(UINT guest_w, UINT guest_h,
                             UINT *scene_w, UINT *scene_h)
{
    const D3D8DisplayPolicy *p = d3d8_display_policy();

    if (g_vr_scene_w && g_vr_scene_h) {
        if (scene_w) *scene_w = g_vr_scene_w;
        if (scene_h) *scene_h = g_vr_scene_h;
        return;
    }

    if (scene_w) *scene_w = guest_w * p->scale;
    if (scene_h) *scene_h = guest_h * p->scale;
}

void d3d8_display_output_shape(UINT scene_w, UINT scene_h,
                               UINT *shape_w, UINT *shape_h)
{
    if (d3d8_display_wide_now()) {
        /* The frame is anamorphic: the title squeezed a 16:9 view into
         * whatever buffer it renders to, and the display is meant to
         * stretch it back. Presenting it at its own shape would be the
         * squeeze left in. */
        if (shape_w) *shape_w = 16;
        if (shape_h) *shape_h = 9;
    } else {
        if (shape_w) *shape_w = scene_w;
        if (shape_h) *shape_h = scene_h;
    }
}

/* The widescreen setting, not d3d8_display_wide_now: a window lasts the
 * whole run, and the screens a title calls 4:3 are shown in it between
 * bars. */
void xbox_D3D8DefaultWindowSize(UINT guest_w, UINT guest_h, UINT *width, UINT *height)
{
    int w, h;

    recomp_window_size((int)guest_w, (int)guest_h, d3d8_display_policy()->widescreen,
                       &w, &h);
    if (width)  *width = (UINT)w;
    if (height) *height = (UINT)h;
}

D3D8DisplayFit d3d8_display_fit(UINT shape_w, UINT shape_h, UINT bb_w, UINT bb_h)
{
    D3D8DisplayFit f;

    f.x = f.y = 0;
    f.w = bb_w;
    f.h = bb_h;
    if (!shape_w || !shape_h || !bb_w || !bb_h)
        return f;

    /* Compare shapes in integers: shape_w/shape_h against bb_w/bb_h. */
    if ((uint64_t)shape_w * bb_h > (uint64_t)bb_w * shape_h) {
        /* The window is taller than the picture: bars above and below. */
        f.h = (UINT)(((uint64_t)bb_w * shape_h) / shape_w);
        if (!f.h) f.h = 1;
        f.y = (bb_h - f.h) / 2;
    } else if ((uint64_t)shape_w * bb_h < (uint64_t)bb_w * shape_h) {
        /* The window is wider: bars to the left and right. */
        f.w = (UINT)(((uint64_t)bb_h * shape_w) / shape_h);
        if (!f.w) f.w = 1;
        f.x = (bb_w - f.w) / 2;
    }
    return f;
}

/* ================================================================
 * Resolve
 * ================================================================ */

/* origin: where the picture starts inside the back buffer, subtracted
 * because SV_Position counts from the buffer's corner and not the
 * viewport's. ratio: scene texels per output pixel. texel: one over the
 * scene size, for normalised sampling.
 *
 * TAPS x TAPS bilinear samples spread across each output pixel's
 * footprint. Bilinear rather than Load so a ratio that is not a whole
 * number -- which is most window sizes -- still resolves smoothly, and so
 * a window larger than the scene magnifies cleanly instead of blocking
 * up. At a whole-number ratio with taps to match, this is the box filter
 * that makes the supersampling exact. */
typedef struct {
    float origin_x, origin_y, ratio_x, ratio_y;
    float texel_x, texel_y, inv_taps, gamma;   /* gamma: 1 to look up the ramp */
    float bright, contrast, colour, inv_gamma; /* the player's grade (d3d8_display_set_grade) */
    float tint_r, tint_g, tint_b, graded;      /* warmth as a tint; graded: 1 to apply it */
} ResolveConstants;

static struct { int on; float b, c, s, g, w; } g_grade = { 0, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f };

void d3d8_display_set_grade(float brightness, float contrast, float colour, float gamma,
                            float warmth)
{
    g_grade.b = brightness;
    g_grade.c = contrast;
    g_grade.s = colour;
    g_grade.g = gamma > 0.05f ? gamma : 1.0f;
    g_grade.w = warmth;
    g_grade.on = !(brightness == 1.0f && contrast == 1.0f && colour == 1.0f &&
                   g_grade.g == 1.0f && warmth == 0.0f);
}

static const char kSource[] =
    "cbuffer Resolve : register(b7) { float4 p; float4 q; float4 gr; float4 tn; };\n"
    "struct VSOut { float4 pos : SV_Position; };\n"
    "VSOut vs_main(uint id : SV_VertexID) {\n"
    "    float2 c = float2((id << 1) & 2, id & 2);\n"   /* one oversized triangle */
    "    VSOut o;\n"
    "    o.pos = float4(c * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "    return o;\n"
    "}\n"
    "Texture2D<float4> scene : register(t9);\n"
    "Texture2D<float4> ramp : register(t10);\n"
    "SamplerState smp : register(s9);\n"
    "float4 ps_main(VSOut i) : SV_Target {\n"
    /* The footprint's corner: SV_Position is the pixel's centre (x + 0.5),
     * and the taps below already step to their own centres, so counting
     * from the centre put every tap half an output pixel right and down --
     * at scale 1 the presented frame was each 2x2 block of the scene
     * averaged, a half-pixel blur, and at 2x the box filter read the wrong
     * four texels. */
    "    float2 base = (i.pos.xy - 0.5 - p.xy) * p.zw;\n"
    "    float2 step = p.zw / TAPS;\n"
    "    float4 sum = 0;\n"
    "    [unroll] for (int y = 0; y < TAPS; y++)\n"
    "        [unroll] for (int x = 0; x < TAPS; x++)\n"
    "            sum += scene.SampleLevel(smp,\n"
    "                       (base + (float2(x, y) + 0.5) * step) * q.xy, 0);\n"
    "    float4 c = sum * q.z;\n"
    /* The title's gamma ramp (d3d8_display_set_gamma), as the console's DAC
     * applies it at scan-out: each channel looked up in its own column. */
    "    if (q.w > 0.5) {\n"
    "        int3 k = int3(saturate(c.rgb) * 255.0 + 0.5);\n"
    "        c.rgb = float3(ramp.Load(int3(k.r, 0, 0)).r, ramp.Load(int3(k.g, 0, 0)).g,\n"
    "                       ramp.Load(int3(k.b, 0, 0)).b);\n"
    "    }\n"
    /* The player's grade: contrast round the middle grey, brightness,
     * colour (towards or away from the grey of the same brightness),
     * warmth as a tint, then gamma (above 1 lifts the dark). */
    "    if (tn.w > 0.5) {\n"
    "        float3 x = (c.rgb - 0.5) * gr.y + 0.5;\n"
    "        x *= gr.x;\n"
    "        float l = dot(x, float3(0.2126, 0.7152, 0.0722));\n"
    "        x = lerp(float3(l, l, l), x, gr.z) * tn.rgb;\n"
    "        c.rgb = pow(saturate(x), gr.w);\n"
    "    }\n"
    "    return c;\n"
    "}\n";

static struct {
    RhiShader      *vs;
    RhiShader      *ps;
    RhiBuffer      *cb;
    RhiBlendState  *blend;
    RhiDepthState  *depth;
    RhiRasterState *raster;
    RhiSampler     *sampler;
    RhiImage       *ramp_img;           /* 256x1: the gamma ramp, R G B in place */
    RhiView        *ramp_view;
    UINT            taps;                /* what the shaders were built for */
    int             tried, failed;
} g;

/* The title's gamma ramp (D3DDevice_SetGammaRamp, hle_d3d8.c). The console
 * applies it in the DAC as each frame is scanned out, so nothing drawn
 * shows it and only the present can; an identity ramp costs nothing. */
static struct {
    uint8_t rgba[256 * 4];
    int     on, dirty;
} g_gamma;

void d3d8_display_set_gamma(const uint8_t red[256], const uint8_t green[256],
                            const uint8_t blue[256])
{
    int i, identity = 1;

    for (i = 0; i < 256; i++) {
        g_gamma.rgba[i * 4 + 0] = red[i];
        g_gamma.rgba[i * 4 + 1] = green[i];
        g_gamma.rgba[i * 4 + 2] = blue[i];
        g_gamma.rgba[i * 4 + 3] = 0xFF;
        if (red[i] != i || green[i] != i || blue[i] != i)
            identity = 0;
    }
    g_gamma.on = !identity;
    g_gamma.dirty = 1;
}

int d3d8_display_passthrough(void)
{
    return !g_gamma.on && !g_grade.on;
}

/* RECOMP_D3D8_GRADE=b,c,s,g,w (research): a grade without the VR menu, read
 * once. */
static void grade_env(void)
{
    static int read;
    const char *v;
    float b, ct, s, gm, w;

    if (read)
        return;
    read = 1;
    v = getenv("RECOMP_D3D8_GRADE");
    if (v && sscanf(v, "%f,%f,%f,%f,%f", &b, &ct, &s, &gm, &w) == 5) {
        d3d8_display_set_grade(b, ct, s, gm, w);
        fprintf(stderr, "[D3D8] display grade %.2f %.2f %.2f %.2f %.2f (RECOMP_D3D8_GRADE)\n",
                b, ct, s, gm, w);
    }
}

/* The grade is one the blends below can make: brightness, contrast and
 * warmth, each channel a straight line; COLOUR mixes the channels and
 * GAMMA is a curve, and both need the picture read. */
static int grade_is_lines(void)
{
    return g_grade.s == 1.0f && g_grade.g == 1.0f;
}

/* The next resolve leaves the grade out: the scene it reads was graded in
 * place (d3d8_display_grade_in_place). */
static int g_grade_done;

void d3d8_display_grade_done(void)
{
    g_grade_done = 1;
}

/* The ramp as a texture the resolve reads, made and refilled here, on the
 * thread that presents. 1 when it should be applied. */
static int gamma_ready(void)
{
    if (!g_gamma.on)
        return 0;
    if (!g.ramp_img) {
        RhiImageDesc d;
        memset(&d, 0, sizeof d);
        d.type = RHI_IMAGE_2D;
        d.width = 256;
        d.height = 1;
        d.depth = 1;
        d.mip_levels = 1;
        d.format = RHI_FORMAT_R8G8B8A8_UNORM;
        d.samples = 1;
        d.usage = RHI_USAGE_DEFAULT;
        d.bind = RHI_BIND_SAMPLED;
        if (!(g.ramp_img = rhi_image_create(&d, NULL)) ||
            !(g.ramp_view = rhi_view_create(g.ramp_img, RHI_VIEW_SAMPLED, NULL))) {
            g_gamma.on = 0;
            return 0;
        }
        g_gamma.dirty = 1;
    }
    if (g_gamma.dirty) {
        rhi_image_update(g.ramp_img, 0, NULL, g_gamma.rgba, 256 * 4, 256 * 4);
        g_gamma.dirty = 0;
    }
    return 1;
}

static void fail(const char *what)
{
    g.failed = 1;
    fprintf(stderr, "D3D8 display: %s failed; the scene cannot be "
            "resolved and the window will stay blank\n", what);
    fflush(stderr);
}

static RhiShader *compile_one(uint32_t stage, const char *entry, const char *target,
                              const RhiMacro *macros)
{
    RhiShaderSource src;
    RhiShader *s;
    char err[2048];

    memset(&src, 0, sizeof src);
    src.hlsl = kSource;
    src.len = sizeof kSource - 1;
    src.name = "display_resolve";
    src.macros = macros;
    src.entry = entry;
    src.target = target;
    s = rhi_shader_create(stage, &src, err, sizeof err);
    if (!s) {
        if (err[0])
            fprintf(stderr, "D3D8 display: %s\n", err);
        fail("shader creation");
    }
    return s;
}

static int create(UINT taps)
{
    RhiMacro macros[2];
    char taps_text[16];
    RhiBufferDesc bd;
    RhiBlendDesc bl;
    RhiDepthDesc ds;
    RhiRasterDesc rd;
    RhiSamplerDesc sm;

    if (g.failed) return 0;
    if (g.tried && g.taps == taps) return g.ps != NULL;
    if (!rhi_device_ready()) { g.failed = 1; return 0; }

    /* The tap count follows the window, not the scale: a window of a
     * different shape from the scene gets a different ratio, and one
     * that is resized gets a new one mid-run. Rebuild the two shaders
     * for it and keep everything else. */
    if (g.tried) {
        rhi_shader_destroy(g.vs); g.vs = NULL;
        rhi_shader_destroy(g.ps); g.ps = NULL;
    }
    g.tried = 1;
    g.taps = taps;

    snprintf(taps_text, sizeof taps_text, "%u", taps);
    macros[0].name = "TAPS";
    macros[0].value = taps_text;
    macros[1].name = NULL;
    macros[1].value = NULL;

    if (!(g.vs = compile_one(RHI_STAGE_VERTEX, "vs_main", "vs_4_0", macros))) return 0;
    if (!(g.ps = compile_one(RHI_STAGE_PIXEL, "ps_main", "ps_4_0", macros))) return 0;

    if (g.cb)
        return 1;                       /* rebuild: the rest already exists */

    memset(&bd, 0, sizeof bd);
    bd.size = sizeof(ResolveConstants);
    bd.usage = RHI_USAGE_DYNAMIC;
    bd.bind = RHI_BIND_UNIFORM;
    bd.cpu_access = RHI_CPU_WRITE;
    if (!(g.cb = rhi_buffer_create(&bd, NULL))) { fail("CreateBuffer"); return 0; }

    /* Opaque, depthless, unculled: this pass replaces the target. */
    memset(&bl, 0, sizeof bl);
    bl.write_mask = RHI_WRITE_ALL;
    if (!(g.blend = rhi_blend_state_create(&bl))) { fail("CreateBlendState"); return 0; }

    memset(&ds, 0, sizeof ds);
    if (!(g.depth = rhi_depth_state_create(&ds))) { fail("CreateDepthStencilState"); return 0; }

    memset(&rd, 0, sizeof rd);
    rd.fill = RHI_FILL_SOLID;
    rd.cull = RHI_CULL_NONE;
    rd.depth_clip = 1;
    if (!(g.raster = rhi_raster_state_create(&rd))) { fail("CreateRasterizerState"); return 0; }

    memset(&sm, 0, sizeof sm);
    sm.filter = RHI_FILTER_LINEAR;
    sm.address_u = sm.address_v = sm.address_w = RHI_ADDRESS_CLAMP;
    sm.compare = RHI_CMP_NEVER;
    sm.max_lod = 3.402823466e+38f;          /* D3D11_FLOAT32_MAX */
    if (!(g.sampler = rhi_sampler_create(&sm))) { fail("CreateSamplerState"); return 0; }

    return 1;
}

HRESULT d3d8_display_resolve(RhiView *scene, UINT scene_w, UINT scene_h,
                             RhiView *out, D3D8DisplayFit fit)
{
    return d3d8_display_resolve_part(scene, scene_w, scene_h, scene_w, scene_h, out, fit);
}

HRESULT d3d8_display_resolve_part(RhiView *scene, UINT scene_w, UINT scene_h, UINT part_w, UINT part_h,
                                  RhiView *out, D3D8DisplayFit fit)
{
    RhiOutputState saved;
    RhiViewport vp;
    float blend_factor[4] = { 1, 1, 1, 1 };
    UINT taps;
    void *mapped;

    if (!scene || !out || !fit.w || !fit.h || !scene_h || !scene_w)
        return E_INVALIDARG;
    if (!part_w || part_w > scene_w)
        part_w = scene_w;
    if (!part_h || part_h > scene_h)
        part_h = scene_h;

    /* Square taps, from the vertical ratio: the horizontal one is the
     * same whenever the fit preserved the scene's shape, which it does,
     * and averaging a non-square block would soften one axis more than
     * the other. Rounded rather than truncated so a ratio just under a
     * whole number keeps the taps that ratio deserves. */
    taps = (part_h + fit.h / 2) / fit.h;
    if (taps < 1) taps = 1;
    if (taps > 8) taps = 8;
    if (!create(taps)) return E_FAIL;

    rhi_output_save(&saved);

    if ((mapped = rhi_buffer_map(g.cb, RHI_MAP_WRITE_DISCARD)) != NULL) {
        ResolveConstants c;
        c.origin_x = (float)fit.x;
        c.origin_y = (float)fit.y;
        c.ratio_x = (float)part_w / (float)fit.w;
        c.ratio_y = (float)part_h / (float)fit.h;
        c.texel_x = 1.0f / (float)scene_w;
        c.texel_y = 1.0f / (float)scene_h;
        c.inv_taps = 1.0f / (float)(taps * taps);
        c.gamma = gamma_ready() ? 1.0f : 0.0f;
        grade_env();
        c.bright = g_grade.b;
        c.contrast = g_grade.c;
        c.colour = g_grade.s;
        c.inv_gamma = 1.0f / g_grade.g;
        c.tint_r = 1.0f + 0.30f * g_grade.w;
        c.tint_g = 1.0f + 0.05f * g_grade.w;
        c.tint_b = 1.0f - 0.30f * g_grade.w;
        c.graded = g_grade.on && !g_grade_done ? 1.0f : 0.0f;
        g_grade_done = 0;
        memcpy(mapped, &c, sizeof c);
        rhi_buffer_unmap(g.cb);
    }

    vp.x = (float)fit.x;
    vp.y = (float)fit.y;
    vp.width = (float)fit.w;
    vp.height = (float)fit.h;
    vp.min_depth = 0.0f;
    vp.max_depth = 1.0f;
    rhi_set_render_target(out, NULL);
    /* The bars. Cheaper than tracking whether the window changed shape,
     * and it costs one clear of a buffer that is about to be presented. */
    {
        float black[4] = { 0, 0, 0, 1 };
        rhi_clear_color(out, black);
    }
    rhi_set_viewports(1, &vp);
    rhi_set_vertex_layout(NULL);
    rhi_set_topology(RHI_TOPOLOGY_TRIANGLES);
    rhi_set_shader(RHI_STAGE_VERTEX, g.vs);
    rhi_set_shader(RHI_STAGE_PIXEL, g.ps);
    rhi_set_uniform_buffers(RHI_STAGE_PIXEL, 7, 1, &g.cb);
    rhi_set_textures(9, 1, &scene);
    rhi_set_textures(10, 1, g_gamma.on ? &g.ramp_view : &scene);   /* bound either way */
    rhi_set_samplers(9, 1, &g.sampler);
    rhi_set_blend_state(g.blend, blend_factor, 0xFFFFFFFF);
    rhi_set_depth_state(g.depth, 0);
    rhi_set_raster_state(g.raster);
    rhi_draw(3, 0);

    /* The scene must not stay bound as a shader input: it is the render
     * target again as soon as the next frame starts. */
    {
        RhiView *none = NULL;
        rhi_set_textures(9, 1, &none);
        rhi_set_textures(10, 1, &none);
    }
    rhi_output_restore(&saved);
    return S_OK;
}

/* ================================================================
 * The grade in place
 * ================================================================
 *
 * The grade without the resolve: onto a picture where it lies, by blending
 * flat colours over it, no picture read. For VR, where a frame is drawn
 * straight into the headset's image and a resolve is a copy of both eyes
 * that costs 2.8 ms of the GPU a title frame (a Quest 3: with CONTRAST at
 * 105%, every frame was copied for it).
 *
 * With COLOUR and GAMMA at none the grade is a line for each channel,
 * f(x) = A x + B, cut off at 0 and 1: A = contrast x brightness x tint,
 * B = (1 - contrast) / 2 x brightness x tint. A target of 8 bits cuts off
 * each blend's result the same way, so in the right order the blends give
 * f itself:
 *   contrast over 1 (B under 0): f = A (x - k), k = (1 - 1 / contrast) / 2.
 *     Take k off (the destination less the colour), then times A.
 *   contrast under 1 (B over 0): times A, then B added.
 * Times A is the colour A / 2 blended as colour x destination + destination
 * x colour, for A up to 2; a larger A in two or more such steps. The alpha
 * is left as it is. Each blend's result is rounded to the target's 8 bits,
 * so a channel comes out within a step or two of the resolve's
 * (measured). */
static const char kGradeSource[] =
    "cbuffer Grade : register(b7) { float4 k; };\n"
    "struct VSOut { float4 pos : SV_Position; };\n"
    "VSOut vs_main(uint id : SV_VertexID) {\n"
    "    float2 c = float2((id << 1) & 2, id & 2);\n"
    "    VSOut o;\n"
    "    o.pos = float4(c * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "    return o;\n"
    "}\n"
    "float4 ps_main(VSOut i) : SV_Target { return k; }\n";

static struct {
    RhiShader      *vs, *ps;
    RhiBuffer      *cb;
    RhiBlendState  *times, *plus, *less;
    RhiDepthState  *depth;
    RhiRasterState *raster;
    int             tried, ok;
} gi;

static int grade_create(void)
{
    RhiShaderSource src;
    RhiBufferDesc bd;
    RhiBlendDesc bl;
    RhiDepthDesc ds;
    RhiRasterDesc rd;
    char err[1024];

    if (gi.tried)
        return gi.ok;
    if (!rhi_device_ready())
        return 0;                       /* asked again */
    gi.tried = 1;
    memset(&src, 0, sizeof src);
    src.hlsl = kGradeSource;
    src.len = sizeof kGradeSource - 1;
    src.name = "display_grade";
    src.entry = "vs_main";
    src.target = "vs_4_0";
    err[0] = 0;
    gi.vs = rhi_shader_create(RHI_STAGE_VERTEX, &src, err, sizeof err);
    src.entry = "ps_main";
    src.target = "ps_4_0";
    if (gi.vs)
        gi.ps = rhi_shader_create(RHI_STAGE_PIXEL, &src, err, sizeof err);
    memset(&bd, 0, sizeof bd);
    bd.size = 16;
    bd.usage = RHI_USAGE_DYNAMIC;
    bd.bind = RHI_BIND_UNIFORM;
    bd.cpu_access = RHI_CPU_WRITE;
    gi.cb = rhi_buffer_create(&bd, NULL);
    memset(&bl, 0, sizeof bl);
    bl.enable = 1;
    bl.write_mask = RHI_WRITE_R | RHI_WRITE_G | RHI_WRITE_B;
    bl.src_alpha = RHI_BLEND_ZERO;
    bl.dst_alpha = RHI_BLEND_ONE;
    bl.op_alpha = RHI_BLEND_OP_ADD;
    bl.src = RHI_BLEND_DEST_COLOR;      /* colour x destination + destination x colour */
    bl.dst = RHI_BLEND_SRC_COLOR;
    bl.op = RHI_BLEND_OP_ADD;
    gi.times = rhi_blend_state_create(&bl);
    bl.src = bl.dst = RHI_BLEND_ONE;    /* destination + colour */
    gi.plus = rhi_blend_state_create(&bl);
    bl.op = RHI_BLEND_OP_REV_SUBTRACT;  /* destination - colour */
    gi.less = rhi_blend_state_create(&bl);
    memset(&ds, 0, sizeof ds);
    gi.depth = rhi_depth_state_create(&ds);
    memset(&rd, 0, sizeof rd);
    rd.fill = RHI_FILL_SOLID;
    rd.cull = RHI_CULL_NONE;
    rd.depth_clip = 1;
    gi.raster = rhi_raster_state_create(&rd);
    gi.ok = gi.vs && gi.ps && gi.cb && gi.times && gi.plus && gi.less && gi.depth && gi.raster;
    if (!gi.ok)
        fprintf(stderr, "[D3D8] display: the grade in place could not be made (%s): the resolve "
                "applies it\n", err[0] ? err : "a state or a buffer");
    return gi.ok;
}

/* 1 when a picture can only come right through the resolve: the title's
 * gamma ramp, a grade the blends cannot make, or blends that could not be
 * made here. */
int d3d8_display_needs_copy(void)
{
    grade_env();
    return g_gamma.on || (g_grade.on && (!grade_is_lines() || (gi.tried && !gi.ok)));
}

static int grade_blend(RhiBlendState *how, const float rgb[3])
{
    float bf[4] = { 1, 1, 1, 1 }, k[4];
    void *mapped = rhi_buffer_map(gi.cb, RHI_MAP_WRITE_DISCARD);

    if (!mapped)
        return 0;
    k[0] = rgb[0];
    k[1] = rgb[1];
    k[2] = rgb[2];
    k[3] = 1.0f;
    memcpy(mapped, k, sizeof k);
    rhi_buffer_unmap(gi.cb);
    rhi_set_uniform_buffers(RHI_STAGE_PIXEL, 7, 1, &gi.cb);
    rhi_set_blend_state(how, bf, 0xFFFFFFFF);
    rhi_draw(3, 0);
    return 1;
}

int d3d8_display_grade_in_place(RhiView *target, UINT w, UINT h)
{
    RhiOutputState saved;
    RhiViewport vp;
    float a[3], t[3], step[3], most = 0.0f;
    int i, n, steps = 1, ok = 1;

    grade_env();
    if (!target || !w || !h || !g_grade.on || g_gamma.on || !grade_is_lines() || !grade_create())
        return 0;
    t[0] = 1.0f + 0.30f * g_grade.w;    /* the resolve's tint (ResolveConstants) */
    t[1] = 1.0f + 0.05f * g_grade.w;
    t[2] = 1.0f - 0.30f * g_grade.w;
    for (i = 0; i < 3; i++) {
        a[i] = g_grade.c * g_grade.b * t[i];
        if (a[i] < 0.0f)
            a[i] = 0.0f;
        if (a[i] > most)
            most = a[i];
    }
    while (steps < 4 && powf(most, 1.0f / (float)steps) > 2.0f)
        steps++;

    rhi_output_save(&saved);
    vp.x = vp.y = 0.0f;
    vp.width = (float)w;
    vp.height = (float)h;
    vp.min_depth = 0.0f;
    vp.max_depth = 1.0f;
    rhi_set_render_target(target, NULL);
    rhi_set_viewports(1, &vp);
    rhi_set_vertex_layout(NULL);
    rhi_set_topology(RHI_TOPOLOGY_TRIANGLES);
    rhi_set_shader(RHI_STAGE_VERTEX, gi.vs);
    rhi_set_shader(RHI_STAGE_PIXEL, gi.ps);
    rhi_set_depth_state(gi.depth, 0);
    rhi_set_raster_state(gi.raster);
    if (g_grade.c > 1.0f) {
        step[0] = step[1] = step[2] = 0.5f * (1.0f - 1.0f / g_grade.c);
        ok = ok && grade_blend(gi.less, step);
    }
    if (a[0] != 1.0f || a[1] != 1.0f || a[2] != 1.0f) {
        for (i = 0; i < 3; i++)
            step[i] = 0.5f * powf(a[i], 1.0f / (float)steps);
        for (n = 0; n < steps; n++)
            ok = ok && grade_blend(gi.times, step);
    }
    if (g_grade.c < 1.0f) {
        for (i = 0; i < 3; i++)
            step[i] = 0.5f * (1.0f - g_grade.c) * g_grade.b * t[i];
        ok = ok && grade_blend(gi.plus, step);
    }
    rhi_output_restore(&saved);
    return ok;
}

void d3d8_display_shutdown(void)
{
    rhi_shader_destroy(gi.vs);           gi.vs = NULL;
    rhi_shader_destroy(gi.ps);           gi.ps = NULL;
    rhi_buffer_destroy(gi.cb);           gi.cb = NULL;
    rhi_blend_state_destroy(gi.times);   gi.times = NULL;
    rhi_blend_state_destroy(gi.plus);    gi.plus = NULL;
    rhi_blend_state_destroy(gi.less);    gi.less = NULL;
    rhi_depth_state_destroy(gi.depth);   gi.depth = NULL;
    rhi_raster_state_destroy(gi.raster); gi.raster = NULL;
    gi.tried = gi.ok = 0;
    rhi_shader_destroy(g.vs);            g.vs = NULL;
    rhi_shader_destroy(g.ps);            g.ps = NULL;
    rhi_buffer_destroy(g.cb);            g.cb = NULL;
    rhi_blend_state_destroy(g.blend);    g.blend = NULL;
    rhi_depth_state_destroy(g.depth);    g.depth = NULL;
    rhi_raster_state_destroy(g.raster);  g.raster = NULL;
    rhi_sampler_destroy(g.sampler);      g.sampler = NULL;
    rhi_view_destroy(g.ramp_view);       g.ramp_view = NULL;
    rhi_image_destroy(g.ramp_img);       g.ramp_img = NULL;
    g.tried = 0;
    g.failed = 0;
}

