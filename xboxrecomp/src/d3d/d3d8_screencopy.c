/*
 * d3d8_screencopy.c -- the finished frame, copied into a texture.
 *
 * A title that post-processes its own image reads the screen back: it copies
 * the back buffer into a texture and draws that texture over the scene again,
 * for a glow, a soften, a heat haze. On the console the GPU does the copy and
 * the texture's memory is the framebuffer's.
 *
 * Under shadow mode the title's own copy still happens, but it happens in the
 * guest's world, where nothing is rendered -- so the texture it reads back is
 * all zeros, and drawing it over the scene blends black over everything.
 * TimeSplitters 2 does exactly this, three times a frame, and it cost the
 * picture 62% of its brightness before this existed.
 *
 * So the copy is done here as well, from the host's back buffer into the host
 * texture standing in for the title's. It is a draw rather than a resource
 * copy because the two rarely agree on format: the swap chain is RGBA and a
 * title's texture is usually BGRA, which D3D11 will not copy between. Reading
 * with Load at integer pixels also means no sampler is bound, so a texture
 * stage the title set is left alone -- the same rule d3d8_overlay.c follows
 * and for the same reason.
 */
#include "d3d8_internal.h"
#include "d3d8_xbox.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct {
    int             tried, failed;
    RhiView        *back_srv;       /* the scene, which the device owns */
    RhiShader      *vs;
    RhiShader      *ps;
    RhiBuffer      *cb;
    RhiBlendState  *blend;
    RhiDepthState  *depth;
    RhiRasterState *raster;
    unsigned long   copies, skipped;
    unsigned long   corner_left;    /* copies made with the lights left queued */
} g;

/* Whether a copy of the screen draws the queued lights first (below):
 * RECOMP_D3D8_LIGHTS_AT_COPY=1 only. */
static int lights_at_copy(void)
{
    static int on = -1;

    if (on < 0) {
        const char *v = getenv("RECOMP_D3D8_LIGHTS_AT_COPY");
        on = v && *v == '1';
    }
    return on;
}

/* Source pixel = destination pixel * scale + offset. Scale is one when the
 * sizes agree, which they do whenever a title reads back its whole screen;
 * the offset places a rectangle (xbox_D3D8CopyBackBufferRectToTexture). */
typedef struct { float scale_x, scale_y, off_x, off_y; } ScreenCopyConstants;

static const char kSource[] =
    "cbuffer ScreenCopy : register(b7) { float4 scale; };\n"
    "struct VSOut { float4 pos : SV_Position; };\n"
    "VSOut vs_main(uint id : SV_VertexID) {\n"
    "    float2 c = float2((id << 1) & 2, id & 2);\n"   /* one oversized triangle */
    "    VSOut o;\n"
    "    o.pos = float4(c * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "    return o;\n"
    "}\n"
    "Texture2D<float4> screen : register(t9);\n"
    "float4 ps_main(VSOut i) : SV_Target {\n"
    "    int2 p = int2(i.pos.xy * scale.xy + scale.zw);\n"
    "    return screen.Load(int3(p, 0));\n"
    "}\n";

static void fail(const char *what)
{
    g.failed = 1;
    fprintf(stderr, "D3D8 screen copy: %s failed; a title that reads its "
            "own screen back will see black\n", what);
    fflush(stderr);
}

static RhiShader *compile_one(uint32_t stage, const char *entry, const char *target)
{
    RhiShaderSource src;
    RhiShader *s;
    char err[2048];

    memset(&src, 0, sizeof src);
    src.hlsl = kSource;
    src.len = sizeof kSource - 1;
    src.name = "screencopy";
    src.entry = entry;
    src.target = target;
    s = rhi_shader_create(stage, &src, err, sizeof err);
    if (!s) {
        if (err[0])
            fprintf(stderr, "D3D8 screen copy: %s\n", err);
        fail(stage == RHI_STAGE_VERTEX ? "the vertex shader" : "the pixel shader");
    }
    return s;
}

static int create(void)
{
    RhiBufferDesc bd;
    RhiBlendDesc bl;
    RhiDepthDesc ds;
    RhiRasterDesc rd;

    if (g.failed) return 0;
    if (g.tried) return g.back_srv != NULL;
    g.tried = 1;
    if (!rhi_device_ready()) { g.failed = 1; return 0; }

    /* The scene the title has been drawing into, which is the swap chain's
     * own back buffer only while nothing is scaled. Reading the back
     * buffer directly would be wrong above scale 1: the resolve that fills
     * it has not run yet this frame, so it still holds the last one. */
    g.back_srv = d3d8_GetSceneView();
    if (!g.back_srv) { fail("GetSceneView"); return 0; }

    if (!(g.vs = compile_one(RHI_STAGE_VERTEX, "vs_main", "vs_4_0"))) return 0;
    if (!(g.ps = compile_one(RHI_STAGE_PIXEL, "ps_main", "ps_4_0"))) return 0;

    memset(&bd, 0, sizeof bd);
    bd.size = sizeof(ScreenCopyConstants);
    bd.usage = RHI_USAGE_DYNAMIC;
    bd.bind = RHI_BIND_UNIFORM;
    bd.cpu_access = RHI_CPU_WRITE;
    if (!(g.cb = rhi_buffer_create(&bd, NULL))) { fail("CreateBuffer"); return 0; }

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
    return 1;
}

/* One pass of the copy shader: from `source` into `rtv`, over `vp`. */
static void copy_pass(RhiView *rtv, const RhiViewport *vp, const ScreenCopyConstants *c,
                      RhiView *source)
{
    float blend_factor[4] = { 1, 1, 1, 1 };
    void *mapped;

    if ((mapped = rhi_buffer_map(g.cb, RHI_MAP_WRITE_DISCARD)) != NULL) {
        memcpy(mapped, c, sizeof *c);
        rhi_buffer_unmap(g.cb);
    }
    rhi_set_render_target(rtv, NULL);
    rhi_set_viewports(1, vp);
    rhi_set_vertex_layout(NULL);
    rhi_set_topology(RHI_TOPOLOGY_TRIANGLES);
    rhi_set_shader(RHI_STAGE_VERTEX, g.vs);
    rhi_set_shader(RHI_STAGE_PIXEL, g.ps);
    rhi_set_uniform_buffers(RHI_STAGE_PIXEL, 7, 1, &g.cb);
    rhi_set_textures(9, 1, &source);
    rhi_set_blend_state(g.blend, blend_factor, 0xFFFFFFFF);
    rhi_set_depth_state(g.depth, 0);
    rhi_set_raster_state(g.raster);
    rhi_draw(3, 0);
    {
        RhiView *none = NULL;
        rhi_set_textures(9, 1, &none);
    }
}

/* Sharp copies (D3D8Texture.sharp): RECOMP_D3D8_SHARP_COPIES=0 turns them
 * off. Only for a single-level colour texture, and only while the frame is
 * drawn at least a quarter larger than the title's. */
static int sharp_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("RECOMP_D3D8_SHARP_COPIES");
        on = !(v && v[0] == '0');
    }
    return on;
}

void d3d8_texture_sharp_drop(D3D8Texture *tex)
{
    static unsigned long drops;

    if (!tex || !tex->plain_srv)
        return;
    tex->srv = tex->plain_srv;
    tex->plain_srv = NULL;
    d3d8_texture_view_changed((IDirect3DBaseTexture8 *)tex);
    if (++drops <= 4 || drops % 1000 == 0)
        fprintf(stderr, "D3D8 screen copy: a texture copied into sharply is written another "
                "way; sampled at its own %ux%u again (%lu so far)\n",
                tex->width, tex->height, drops);
}

/* The rectangle again into the texture's sharp image, at the frame's
 * resolution: `src` and `ax, ay, w, h` (where it lands, already clipped to
 * the texture) in the title's pixels, kx and ky frame pixels to one. */
static void sharp_copy(D3D8Texture *tex, const RECT *src, LONG ax, LONG ay, LONG w, LONG h,
                       float kx, float ky)
{
    UINT sw = (UINT)((float)tex->width * kx + 0.5f), sh = (UINT)((float)tex->height * ky + 0.5f);
    ScreenCopyConstants c;
    RhiViewport vp;

    float ix, iy;

    /* The image is kept while the frame's size stays within a quarter of
     * what it was made for: dynamic resolution moves the eyes' size every
     * few seconds, and the copy is scaled into the image as it is. */
    if (!tex->sharp || sw * 4u > tex->sharp_w * 5u || sw * 5u < tex->sharp_w * 4u ||
        sh * 4u > tex->sharp_h * 5u || sh * 5u < tex->sharp_h * 4u) {
        static unsigned long made;
        RhiImageDesc d;
        RhiViewDesc vd;

        d3d8_texture_sharp_drop(tex);
        rhi_view_destroy(tex->sharp_srv);
        rhi_view_destroy(tex->sharp_rtv);
        rhi_image_destroy(tex->sharp);
        tex->sharp = NULL;
        tex->sharp_srv = tex->sharp_rtv = NULL;
        tex->sharp_w = tex->sharp_h = 0;
        if (sw > 4096 || sh > 4096)
            return;
        rhi_image_get_desc(tex->image, &d);
        d.width = sw;
        d.height = sh;
        d.mip_levels = 1;
        d.bind = RHI_BIND_SAMPLED | RHI_BIND_RENDER_TARGET;
        d.render_samples = 0;
        d.whole = 1;
        tex->sharp = rhi_image_create(&d, NULL);
        if (tex->sharp) {
            memset(&vd, 0, sizeof vd);
            vd.format = tex->host_format;
            vd.dim = RHI_VIEW_DIM_2D;
            vd.mip_count = 1;
            tex->sharp_srv = rhi_view_create(tex->sharp, RHI_VIEW_SAMPLED, &vd);
            memset(&vd, 0, sizeof vd);
            vd.format = tex->host_format;
            vd.dim = RHI_VIEW_DIM_2D;
            tex->sharp_rtv = rhi_view_create(tex->sharp, RHI_VIEW_RENDER_TARGET, &vd);
        }
        if (!tex->sharp || !tex->sharp_srv || !tex->sharp_rtv) {
            static int said;
            if (!said++)
                fprintf(stderr, "D3D8 screen copy: no %ux%u image to keep a copy sharp in; "
                        "copies stay at the texture's own size\n", sw, sh);
            rhi_view_destroy(tex->sharp_srv);
            rhi_view_destroy(tex->sharp_rtv);
            rhi_image_destroy(tex->sharp);
            tex->sharp = NULL;
            tex->sharp_srv = tex->sharp_rtv = NULL;
            return;
        }
        tex->sharp_w = sw;
        tex->sharp_h = sh;
        if (++made <= 4 || made % 100 == 0)
            fprintf(stderr, "D3D8 screen copy: part of the screen copied into a %ux%u texture is "
                    "kept at the frame's resolution, %ux%u (%lu made)\n", tex->width, tex->height,
                    sw, sh, made);
    }
    ix = (float)tex->sharp_w / (float)tex->width;   /* image pixels to one of the title's */
    iy = (float)tex->sharp_h / (float)tex->height;
    sw = tex->sharp_w;
    sh = tex->sharp_h;
    vp.min_depth = 0.0f;
    vp.max_depth = 1.0f;
    if (!tex->plain_srv) {
        /* Starting sharp: what the texture held, enlarged, so the parts no
         * copy covers stay as they were. */
        vp.x = vp.y = 0.0f;
        vp.width = (float)sw;
        vp.height = (float)sh;
        c.scale_x = (float)tex->width / (float)sw;
        c.scale_y = (float)tex->height / (float)sh;
        c.off_x = c.off_y = 0.0f;
        copy_pass(tex->sharp_rtv, &vp, &c, tex->srv);
        tex->plain_srv = tex->srv;
        tex->srv = tex->sharp_srv;
        d3d8_texture_view_changed((IDirect3DBaseTexture8 *)tex);
    }
    vp.x = (float)ax * ix;
    vp.y = (float)ay * iy;
    vp.width = (float)w * ix;
    vp.height = (float)h * iy;
    c.scale_x = kx / ix;
    c.scale_y = ky / iy;
    c.off_x = (float)(src->left - ax) * kx;
    c.off_y = (float)(src->top - ay) * ky;
    copy_pass(tex->sharp_rtv, &vp, &c, g.back_srv);
}

/* RECOMP_D3D8_SCREENCOPY_PROBE=n: what the source holds at the moment of the
 * first n copies, and whether drawing was going to the scene target at all.
 * The texture layer's own probe reads the destination; when that says "not
 * arriving" this says which side is empty. It reads the scene through
 * rhi_image_readback, so it reports the same under either backend. */
static void probe_source(const RhiOutputState *saved, const D3D8Texture *tex,
                         UINT back_w, UINT back_h)
{
    static int probe = -1;
    static unsigned long said;
    RhiImage *scene;
    RhiImageDesc sd;
    unsigned long long sum = 0;
    unsigned nonzero = 0, samples = 0;
    uint8_t *pixels;

    if (probe < 0) {
        const char *v = getenv("RECOMP_D3D8_SCREENCOPY_PROBE");
        probe = (v && atoi(v) > 0) ? atoi(v) : 0;   /* how many copies to report */
    }
    if (!probe || said++ >= (unsigned long)probe)
        return;

    memset(&sd, 0, sizeof sd);
    scene = d3d8_GetSceneImage();
    if (scene) {
        rhi_image_get_desc(scene, &sd);
        pixels = malloc((size_t)sd.width * sd.height * 4u);
        if (pixels && rhi_image_readback(scene, 0, pixels, sd.width * 4u) == 0) {
            UINT x, y;
            for (y = 0; y < sd.height; y += 16) {
                const uint8_t *row = pixels + (size_t)y * sd.width * 4u;
                for (x = 0; x < sd.width; x += 16) {
                    const uint8_t *p = row + (size_t)x * 4u;
                    sum += (unsigned)p[0] + p[1] + p[2];
                    samples += 3;
                    if (p[0] || p[1] || p[2]) nonzero++;
                }
            }
        }
        free(pixels);
    }
    fprintf(stderr, "D3D8 screen copy probe: scene %ux%u holds mean %.1f/255, %u of %u "
            "non-zero; current target %s the scene; dst %ux%u scale %g x %g\n",
            sd.width, sd.height,
            samples ? (double)sum / samples : 0.0, nonzero, samples / 3u,
            rhi_output_color_is(saved, d3d8_GetDefaultTargetView()) ? "is" : "is NOT",
            tex->width, tex->height,
            tex->width ? (double)back_w / tex->width : 0.0,
            tex->height ? (double)back_h / tex->height : 0.0);
    fflush(stderr);
}

/* The copy itself. With src NULL: the whole frame, scaled to the whole
 * texture. With src: that rectangle of the frame, in the title's own
 * pixels, to the same size at `at` in the texture -- CopyRects does not
 * scale. */
static HRESULT copy_to_texture(IDirect3DTexture8 *dst, const RECT *src, const POINT *at);

HRESULT xbox_D3D8CopyBackBufferToTexture(IDirect3DTexture8 *dst)
{
    return copy_to_texture(dst, NULL, NULL);
}

HRESULT xbox_D3D8CopyBackBufferRectToTexture(IDirect3DTexture8 *dst, const RECT *src,
                                             const POINT *at)
{
    return copy_to_texture(dst, src, at);
}

/* VR (single pass): the whole screen again into tex->vr_sbs, each eye's
 * layer into its half (left | right), for a heat haze to read
 * (d3d8_vr_eyes.h). Called with the copy's pipeline bound. */
static void copy_both_eyes(D3D8Texture *tex, UINT back_w, UINT back_h)
{
    RhiViewport vp;
    ScreenCopyConstants c;
    void *mapped;
    int e;

    if (!tex->vr_sbs) {
        RhiImageDesc d;
        RhiViewDesc vd;

        rhi_image_get_desc(tex->image, &d);
        d.mip_levels = 1;
        tex->vr_sbs = rhi_image_create(&d, NULL);
        if (!tex->vr_sbs)
            return;
        memset(&vd, 0, sizeof vd);
        vd.format = tex->host_format;
        vd.dim = RHI_VIEW_DIM_2D;
        tex->vr_sbs_rtv = rhi_view_create(tex->vr_sbs, RHI_VIEW_RENDER_TARGET, &vd);
        vd.mip_count = 1;
        tex->vr_sbs_srv = rhi_view_create(tex->vr_sbs, RHI_VIEW_SAMPLED, &vd);
        if (!tex->vr_sbs_rtv || !tex->vr_sbs_srv) {
            static int said;
            if (!said++)
                fprintf(stderr, "D3D8 screen copy: no two-eye copy for a heat haze\n");
            rhi_view_destroy(tex->vr_sbs_rtv);
            rhi_view_destroy(tex->vr_sbs_srv);
            rhi_image_destroy(tex->vr_sbs);
            tex->vr_sbs = NULL;
            tex->vr_sbs_rtv = tex->vr_sbs_srv = NULL;
            return;
        }
    }
    rhi_set_render_target(tex->vr_sbs_rtv, NULL);
    for (e = 0; e < 2; e++) {
        RhiView *eye = xbox_D3D8VrSceneLayerView(e, NULL, NULL);
        float half = (float)tex->width * 0.5f;

        vp.x = half * (float)e;
        vp.y = 0.0f;
        vp.width = half;
        vp.height = (float)tex->height;
        vp.min_depth = 0.0f;
        vp.max_depth = 1.0f;
        c.scale_x = half > 0.0f ? (float)back_w / half : 1.0f;
        c.scale_y = tex->height ? (float)back_h / (float)tex->height : 1.0f;
        c.off_x = -vp.x * c.scale_x;
        c.off_y = 0.0f;
        if ((mapped = rhi_buffer_map(g.cb, RHI_MAP_WRITE_DISCARD)) != NULL) {
            memcpy(mapped, &c, sizeof c);
            rhi_buffer_unmap(g.cb);
        }
        rhi_set_viewports(1, &vp);
        rhi_set_textures(9, 1, &eye);
        rhi_draw(3, 0);
    }
    tex->vr_sbs_ok = TRUE;
    {
        static int said;
        if (!said++)
            fprintf(stderr, "[VR] a copy of the whole screen is kept with both eyes side by "
                    "side too, for a heat haze\n");
    }
}

static HRESULT copy_to_texture(IDirect3DTexture8 *dst, const RECT *src, const POINT *at)
{
    D3D8Texture *tex = (D3D8Texture *)dst;
    RhiImage *dst_image;
    RhiView *rtv;
    RhiViewDesc rtvd;
    RhiOutputState saved;
    const char *tag;
    ScreenCopyConstants c;
    RhiViewport vp;
    float blend_factor[4] = { 1, 1, 1, 1 };
    UINT back_w = d3d8_GetBackBufferWidth(), back_h = d3d8_GetBackBufferHeight();
    void *mapped;
    int sharp = 0;                      /* also into tex->sharp (sharp_copy) */
    LONG sharp_at[4] = { 0, 0, 0, 0 };
    float sharp_k[2] = { 1.0f, 1.0f };
    RECT whole;
    const RECT *src_sharp = src;

    if (!rhi_device_ready() || !tex || !tex->image || !back_w || !back_h)
        return E_INVALIDARG;
    if (!create())
        return E_FAIL;

    /* In VR, a copy of the whole screen that nothing drawn reads is left
     * out (d3d8_vr_copy_unneeded). */
    if ((!src || ((UINT)(src->right - src->left) >= back_w * 3u / 4u &&
                  (UINT)(src->bottom - src->top) >= back_h * 3u / 4u)) &&
        tex->screen_copy_full && d3d8_vr_copy_unneeded(tex)) {
        tex->copies_unread++;
        g.skipped++;
        return S_OK;
    }
    /* Lights late, and left queued at a copy of the screen: drawn later,
     * over what the copy is drawn back as. Drawn here, before the
     * first-person gun, they broke the eyes' pass in two: the gun drawn
     * after the lights took a pass of its own that loads both eyes' colour
     * and depth again -- TimeSplitters 2's Ice Station copies its whole
     * screen for an effect several times a frame, 0.3-1.7 ms of the GPU a
     * title frame. A heat haze still draws them first (d3d8_haze.c).
     * RECOMP_D3D8_LIGHTS_AT_COPY=1: drawn at every copy, into it. */
    if (lights_at_copy())
        d3d8_lights_flush("a screen copy");
    else if (!g.corner_left++)
        fprintf(stderr, "[D3D8] lights: left queued at a copy of the screen, drawn later "
                "(RECOMP_D3D8_LIGHTS_AT_COPY=1: drawn into the copy)\n");

    dst_image = tex->image;
    if (!tex->copy_rtv) {
        memset(&rtvd, 0, sizeof rtvd);
        rtvd.format = tex->host_format;
        rtvd.dim = RHI_VIEW_DIM_2D;
        tex->copy_rtv = rhi_view_create(dst_image, RHI_VIEW_RENDER_TARGET, &rtvd);
    }
    rtv = tex->copy_rtv;                /* kept with the texture (tex_Release) */
    if (!rtv) {
        static int said;
        if (!said++)
            fprintf(stderr, "D3D8 screen copy: the destination texture is not a render "
                    "target; nothing copied\n");
        return E_FAIL;
    }

    tag = rhi_pass_tag("a copy of the screen");    /* the GPU's time by pass */
    rhi_output_save(&saved);
    probe_source(&saved, tex, back_w, back_h);

    vp.x = vp.y = 0.0f;
    vp.width = (float)tex->width;
    vp.height = (float)tex->height;
    c.scale_x = tex->width ? (float)back_w / (float)tex->width : 1.0f;
    c.scale_y = tex->height ? (float)back_h / (float)tex->height : 1.0f;
    c.off_x = c.off_y = 0.0f;
    if (src) {
        /* The rectangle is in the title's pixels and the frame may be
         * rendered larger (RECOMP_RES_SCALE): one texture pixel is
         * back/guest frame pixels. A title drawing its handheld's map into
         * a corner of the back buffer and copying that corner out got the
         * whole frame squeezed into the texture, map and all. */
        UINT guest_w = d3d8_GetGuestWidth(), guest_h = d3d8_GetGuestHeight();
        float kx = guest_w ? (float)back_w / (float)guest_w : 1.0f;
        float ky = guest_h ? (float)back_h / (float)guest_h : 1.0f;
        LONG ax = at ? at->x : 0, ay = at ? at->y : 0;
        LONG w = src->right - src->left, h = src->bottom - src->top;

        if (w <= 0 || h <= 0 || ax >= (LONG)tex->width || ay >= (LONG)tex->height) {
            rhi_output_restore(&saved);
            rhi_pass_tag(tag);
            return S_OK;                /* nothing of it lands in the texture */
        }
        if (ax < 0) { w += ax; ax = 0; }
        if (ay < 0) { h += ay; ay = 0; }
        if (ax + w > (LONG)tex->width)  w = (LONG)tex->width - ax;
        if (ay + h > (LONG)tex->height) h = (LONG)tex->height - ay;
        vp.x = (float)ax;
        vp.y = (float)ay;
        vp.width = (float)w;
        vp.height = (float)h;
        c.scale_x = kx;
        c.scale_y = ky;
        c.off_x = (float)src->left * kx - (float)ax * kx;
        c.off_y = (float)src->top * ky - (float)ay * ky;
        /* Part of a frame drawn larger than the title's: kept at the
         * frame's resolution as well (D3D8Texture.sharp). */
        sharp = sharp_on() && tex->levels == 1 && (kx >= 1.25f || ky >= 1.25f) &&
                !d3d8_format_is_depth(tex->d3d8_format) &&
                (((UINT)(src->right - src->left) * 4u < guest_w * 3u &&
                  (UINT)(src->bottom - src->top) * 4u < guest_h * 3u) || d3d8_screen_inset_on());
        sharp_at[0] = ax; sharp_at[1] = ay; sharp_at[2] = w; sharp_at[3] = h;
        sharp_k[0] = kx; sharp_k[1] = ky;
    } else if (sharp_on() && d3d8_screen_inset_on() && tex->levels == 1 &&
               !d3d8_format_is_depth(tex->d3d8_format) &&
               tex->width == d3d8_GetGuestWidth() && tex->height == d3d8_GetGuestHeight()) {
        /* The whole screen into a texture of the title's screen size, while
         * the title paints a picture into its screen to copy out (the
         * screen's inset): TimeSplitters 2's handheld draws its map, copies
         * the whole screen, and shrinks the map from that copy into the
         * corner it copies onto the handheld. Kept at the frame's resolution
         * too, or the map loses it there. Other whole-screen copies (glows,
         * a soften) stay as they were. */
        UINT guest_w = tex->width, guest_h = tex->height;
        float kx = (float)back_w / (float)guest_w, ky = (float)back_h / (float)guest_h;

        if (kx >= 1.25f || ky >= 1.25f) {
            sharp = 1;
            whole.left = whole.top = 0;
            whole.right = (LONG)guest_w;
            whole.bottom = (LONG)guest_h;
            src_sharp = &whole;
            sharp_at[0] = 0; sharp_at[1] = 0; sharp_at[2] = (LONG)guest_w; sharp_at[3] = (LONG)guest_h;
            sharp_k[0] = kx; sharp_k[1] = ky;
        }
    }
    if ((mapped = rhi_buffer_map(g.cb, RHI_MAP_WRITE_DISCARD)) != NULL) {
        memcpy(mapped, &c, sizeof c);
        rhi_buffer_unmap(g.cb);
    }
    vp.min_depth = 0.0f;
    vp.max_depth = 1.0f;
    rhi_set_render_target(rtv, NULL);
    rhi_set_viewports(1, &vp);
    rhi_set_vertex_layout(NULL);
    rhi_set_topology(RHI_TOPOLOGY_TRIANGLES);
    rhi_set_shader(RHI_STAGE_VERTEX, g.vs);
    rhi_set_shader(RHI_STAGE_PIXEL, g.ps);
    rhi_set_uniform_buffers(RHI_STAGE_PIXEL, 7, 1, &g.cb);
    /* Asked for every time: while frame interpolation draws an in-between
     * frame, the scene is a second image (xbox_D3D8InterpBegin). */
    g.back_srv = d3d8_GetSceneView();
    rhi_set_textures(9, 1, &g.back_srv);
    rhi_set_blend_state(g.blend, blend_factor, 0xFFFFFFFF);
    rhi_set_depth_state(g.depth, 0);
    rhi_set_raster_state(g.raster);
    rhi_draw(3, 0);
    if (sharp)
        sharp_copy(tex, src_sharp, sharp_at[0], sharp_at[1], sharp_at[2], sharp_at[3],
                   sharp_k[0], sharp_k[1]);
    else
        d3d8_texture_sharp_drop(tex);   /* the whole screen, or not larger: the texture's own */
    tex->vr_sbs_ok = FALSE;
    if (d3d8_vr_eyes_layered() &&
        (!src || ((UINT)(src->right - src->left) >= back_w * 3u / 4u &&
                  (UINT)(src->bottom - src->top) >= back_h * 3u / 4u)))
        copy_both_eyes(tex, back_w, back_h);

    /* The back buffer must not stay bound as a shader input while it is the
     * render target again. */
    {
        RhiView *none = NULL;
        rhi_set_textures(9, 1, &none);
    }
    rhi_output_restore(&saved);
    rhi_pass_tag(tag);
    g.copies++;
    tex->copies_unread++;
    /* A draw sampling this is re-presenting the frame, and has to cover
     * the whole of it; see d3d8_draw_escapes_squeeze. */
    tex->screen_copy = TRUE;
    /* The whole screen, not a corner of it (the handheld's map is drawn in a
     * corner and copied from there): in single-pass VR this copy holds only
     * the left eye's picture, so drawing it back over both eyes ghosts the
     * left eye into the right one (d3d8_device.c, xbox_D3D8VrSkipDraw). */
    tex->screen_copy_full = !src || ((UINT)(src->right - src->left) >= back_w * 3u / 4u &&
                                     (UINT)(src->bottom - src->top) >= back_h * 3u / 4u);
    return S_OK;
}

unsigned long xbox_D3D8ScreenCopyCount(void) { return g.copies; }

void xbox_D3D8ScreenCopyShutdown(void)
{
    g.back_srv = NULL;
    rhi_shader_destroy(g.vs);            g.vs = NULL;
    rhi_shader_destroy(g.ps);            g.ps = NULL;
    rhi_buffer_destroy(g.cb);            g.cb = NULL;
    rhi_blend_state_destroy(g.blend);    g.blend = NULL;
    rhi_depth_state_destroy(g.depth);    g.depth = NULL;
    rhi_raster_state_destroy(g.raster);  g.raster = NULL;
    g.tried = 0;
}
