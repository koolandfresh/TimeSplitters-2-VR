/*
 * rhi_eyes -- see CMakeLists.txt.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#endif
#include "rhi.h"
#include "rhi_vulkan_xr.h"

#define W 320
#define H 240
#define LAYERS 3
#define FRAMES_DRAWN 8

static int g_failed;

static void check(int ok, const char *what)
{
    if (!ok)
        g_failed++;
    printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
}

static const char SRC[] =
    "cbuffer C : register(b0) { float4 rect; float4 color; float4 z_shift; };\n"
    "Texture2D tex : register(t0);\n"
    "SamplerState smp : register(s0);\n"
    "struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    /* A rectangle, moved per view by z_shift.y. */
    "V vs_main(uint id : SV_VertexID, uint view : SV_ViewID) {\n"
    "    V o; float2 c = float2(id & 1, id >> 1);\n"
    "    o.pos = float4(lerp(rect.xy, rect.zw, c), z_shift.x, 1);\n"
    "    o.pos.x += z_shift.y * (float)view;\n"
    "    o.uv = c; return o;\n"
    "}\n"
    "float4 ps_flat(V i) : SV_Target { return color; }\n"
    "float4 ps_tex(V i) : SV_Target { return tex.Sample(smp, i.uv); }\n";

typedef struct { float rect[4], color[4], z_shift[4]; } Consts;

static RhiShader *g_vs, *g_flat, *g_texd;
static RhiBuffer *g_cb;
static RhiBlendState *g_opaque, *g_alpha;
static RhiDepthState *g_dwrite, *g_dtest, *g_doff, *g_mark, *g_marked;
static RhiRasterState *g_rs;
static RhiSampler *g_smp;

static RhiShader *shader(uint32_t stage, const char *entry, const char *target)
{
    char err[2048] = "";
    RhiShaderSource s;
    RhiShader *r;
    memset(&s, 0, sizeof s);
    s.hlsl = SRC;
    s.len = strlen(SRC);
    s.name = "rhi_eyes";
    s.entry = entry;
    s.target = target;
    s.optimize = 1;
    if (!(r = rhi_shader_create(stage, &s, err, sizeof err)))
        printf("%s: %s\n", entry, err);
    return r;
}

static void rect(float x0, float y0, float x1, float y1, float z, float shift, uint32_t rgba,
                 RhiDepthState *ds, RhiBlendState *bs, RhiShader *ps)
{
    Consts c = { { x0, y0, x1, y1 }, { 0 }, { 0 } };
    void *p;
    int i;
    for (i = 0; i < 4; i++)
        c.color[i] = (float)((rgba >> (24 - 8 * i)) & 0xFF) / 255.0f;
    c.z_shift[0] = z;
    c.z_shift[1] = shift;
    if ((p = rhi_buffer_map(g_cb, RHI_MAP_WRITE_DISCARD))) {
        memcpy(p, &c, sizeof c);
        rhi_buffer_unmap(g_cb);
    }
    rhi_set_vertex_layout(NULL);
    rhi_set_topology(RHI_TOPOLOGY_TRIANGLE_STRIP);
    rhi_set_shader(RHI_STAGE_VERTEX, g_vs);
    rhi_set_shader(RHI_STAGE_PIXEL, ps);
    rhi_set_uniform_buffers(RHI_STAGE_VERTEX, 0, 1, &g_cb);
    rhi_set_uniform_buffers(RHI_STAGE_PIXEL, 0, 1, &g_cb);
    rhi_set_blend_state(bs, NULL, 0xFFFFFFFFu);
    rhi_set_depth_state(ds, 1);
    rhi_set_raster_state(g_rs);
    rhi_draw(4, 0);
}

static void target(RhiView *c, RhiView *d, uint32_t w, uint32_t h)
{
    RhiViewport vp = { 0, 0, (float)w, (float)h, 0, 1 };
    RhiRect sc = { 0, 0, (int32_t)w, (int32_t)h };
    RhiView *none = NULL;
    rhi_set_textures(0, 1, &none);
    rhi_set_render_target(c, d);
    rhi_set_viewports(1, &vp);
    rhi_set_scissor(&sc);
}

typedef struct { RhiImage *c, *d, *hud, *copy; RhiView *cv, *dv, *hudv, *huds, *copys; } Targets;

static RhiImage *image(uint32_t layers, RhiFormat f, uint32_t bind)
{
    RhiImageDesc d;
    memset(&d, 0, sizeof d);
    d.width = W;
    d.height = H;
    d.depth = layers;
    d.mip_levels = 1;
    d.format = f;
    d.samples = 1;
    d.bind = bind;
    return rhi_image_create(&d, NULL);
}

static RhiView *layered(RhiImage *img, uint32_t kind)
{
    RhiViewDesc d;
    memset(&d, 0, sizeof d);
    d.dim = RHI_VIEW_DIM_2D_ARRAY;
    d.mip_count = 1;
    d.layer_count = LAYERS;
    return rhi_view_create(img, kind, &d);
}

static int make(Targets *t)
{
    t->c = image(LAYERS, RHI_FORMAT_R8G8B8A8_UNORM, RHI_BIND_RENDER_TARGET | RHI_BIND_SAMPLED);
    t->copy = image(LAYERS, RHI_FORMAT_R8G8B8A8_UNORM, RHI_BIND_RENDER_TARGET | RHI_BIND_SAMPLED);
    t->d = image(LAYERS, RHI_FORMAT_D24_UNORM_S8_UINT, RHI_BIND_DEPTH);
    t->hud = image(1, RHI_FORMAT_R8G8B8A8_UNORM, RHI_BIND_RENDER_TARGET | RHI_BIND_SAMPLED);
    if (!t->c || !t->d || !t->hud || !t->copy)
        return 0;
    t->cv = layered(t->c, RHI_VIEW_RENDER_TARGET);
    t->dv = layered(t->d, RHI_VIEW_DEPTH);
    t->hudv = rhi_view_create(t->hud, RHI_VIEW_RENDER_TARGET, NULL);
    t->huds = rhi_view_create(t->hud, RHI_VIEW_SAMPLED, NULL);
    t->copys = rhi_view_create(t->copy, RHI_VIEW_SAMPLED, NULL);
    return t->cv && t->dv && t->hudv && t->huds;
}

static void drop(Targets *t)
{
    rhi_set_render_target(NULL, NULL);
    rhi_view_destroy(t->cv);
    rhi_view_destroy(t->dv);
    rhi_view_destroy(t->hudv);
    rhi_view_destroy(t->huds);
    if (t->copys) rhi_view_destroy(t->copys);
    rhi_image_destroy(t->c);
    rhi_image_destroy(t->copy);
    rhi_image_destroy(t->d);
    rhi_image_destroy(t->hud);
    memset(t, 0, sizeof *t);
}

/* One frame: `views` layers drawn, and with `hud` the side list. */
static void scene(Targets *t, RhiView *tex4, uint32_t views, int frame, RhiOcclusion *q)
{
    static const float back[4] = { 0.1f, 0.2f, 0.3f, 1 }, clear[4] = { 0, 0, 0, 0 };
    float step = (float)(frame % 4) * 0.02f;
    int side;

    rhi_vulkan_set_view_limit(views);
    target(t->cv, t->dv, W, H);
    rhi_clear_color(t->cv, back);
    rhi_clear_depth(t->dv, RHI_CLEAR_DEPTH | RHI_CLEAR_STENCIL, 1.0f, 0);
    rect(-0.8f + step, -0.8f, 0.2f + step, 0.2f, 0.5f, 0.1f, 0xFF0000FFu, g_dwrite, g_opaque, g_flat);
    /* The side list, twice, in the middle of the scene's pass. */
    side = rhi_side(1);
    target(t->hudv, NULL, W, H);
    rhi_clear_color(t->hudv, clear);
    rect(-1, -1, 0, 0, 0, 0, 0x00FF00FFu, g_doff, g_opaque, g_flat);
    if (side)
        rhi_side(0);
    target(t->cv, t->dv, W, H);
    /* behind the first: only its uncovered part shows */
    rect(-0.4f, -0.4f, 0.8f, 0.8f, 0.7f, 0.1f, 0x0000FFFFu, g_dwrite, g_opaque, g_flat);
    side = rhi_side(1);
    target(t->hudv, NULL, W, H);
    rect(0, 0, 1, 1, 0, 0, 0xFFFF00FFu, g_doff, g_opaque, g_flat);
    if (side)
        rhi_side(0);
    rhi_side_flush();
    target(t->cv, t->dv, W, H);
    /* The pass ended by a copy, and resumed: colour and depth loaded. */
    rhi_image_copy(t->copy, t->c);
    rect(-0.9f, 0.5f, 0.9f, 0.9f, 0.6f, 0, 0xFFFFFF80u, g_dtest, g_alpha, g_flat);
    rhi_image_copy(t->copy, t->c);
    /* stencil marked, then drawn only there */
    rect(0.5f, -0.9f, 0.9f, -0.5f, 0.1f, 0.05f, 0x000000FFu, g_mark, g_opaque, g_flat);
    rect(0.3f, -0.9f, 0.7f, -0.3f, 0.1f, 0.05f, 0x00FFFFFFu, g_marked, g_opaque, g_flat);
    if (q && rhi_occlusion_begin() == 0) {
        rect(-0.5f, -0.5f, 0.0f, 0.0f, 0.2f, 0, 0xFF00FFFFu, g_dtest, g_opaque, g_flat);
        rhi_occlusion_end(q);
    }
    /* What the side list drew, and a 4-bit texture. */
    rhi_set_samplers(0, 1, &g_smp);
    rhi_set_textures(0, 1, &t->huds);
    rect(-1, 0.6f, -0.6f, 1, 0, 0, 0, g_doff, g_opaque, g_texd);
    rhi_set_textures(0, 1, &tex4);
    rect(0.6f, 0.6f, 1, 1, 0, 0, 0, g_doff, g_opaque, g_texd);
    rhi_vulkan_flush_frame();
}

static int near_px(const uint8_t *p, int r, int g, int b)
{
    return abs(p[0] - r) < 3 && abs(p[1] - g) < 3 && abs(p[2] - b) < 3;
}

static const uint8_t *px(const uint8_t *img, float x, float y)
{
    int ix = (int)((x + 1) * 0.5f * W), iy = (int)((1 - y) * 0.5f * H);
    return img + ((size_t)iy * W + ix) * 4;
}

static void dump(FILE *f, Targets *t, uint8_t *out)
{
    uint32_t l;
    for (l = 0; l < LAYERS; l++) {
        check(rhi_image_readback(t->c, l, out + (size_t)l * W * H * 4, W * 4) == 0, "a layer read back");
        if (f)
            fwrite(out + (size_t)l * W * H * 4, 1, (size_t)W * H * 4, f);
    }
}

int main(int argc, char **argv)
{
    static uint8_t got[LAYERS * W * H * 4];
    static const uint16_t four[4] = { 0xFF00, 0xF0F0, 0xF00F, 0xFFFF };    /* a r g b: red, green, blue, white */
    RhiDeviceDesc dd;
    RhiBufferDesc bd;
    RhiBlendDesc b;
    RhiDepthDesc d;
    RhiRasterDesc r;
    RhiSamplerDesc s;
    RhiImageDesc id;
    RhiSubresourceData sd;
    RhiImage *img4;
    RhiView *tex4;
    RhiOcclusion q;
    Targets t;
    uint64_t n = 0;
    FILE *f = argc > 1 ? fopen(argv[1], "wb") : NULL;
    int i, counted = 0;

    memset(&dd, 0, sizeof dd);
    dd.width = W;
    dd.height = H;
    dd.buffer_count = 2;
    dd.windowed = 1;
#if defined(_WIN32)
    dd.window = CreateWindowA("STATIC", "rhi_eyes", WS_OVERLAPPEDWINDOW, 0, 0, W, H, NULL, NULL,
                              GetModuleHandleA(NULL), NULL);
#endif
    rhi_select_backend("vulkan");
    if (rhi_device_create(&dd) != 0) {
        printf("no device\n");
        return 1;
    }
    if (!rhi_vulkan_multiview()) {
        printf("no multiview here\n");
        return 1;
    }
    g_vs = shader(RHI_STAGE_VERTEX, "vs_main", "vs_5_0");
    g_flat = shader(RHI_STAGE_PIXEL, "ps_flat", "ps_5_0");
    g_texd = shader(RHI_STAGE_PIXEL, "ps_tex", "ps_5_0");
    if (!g_vs || !g_flat || !g_texd)
        return 1;
    memset(&bd, 0, sizeof bd);
    bd.size = sizeof(Consts);
    bd.usage = RHI_USAGE_DYNAMIC;
    bd.bind = RHI_BIND_UNIFORM;
    bd.cpu_access = RHI_CPU_WRITE;
    g_cb = rhi_buffer_create(&bd, NULL);
    memset(&b, 0, sizeof b);
    b.src = b.src_alpha = RHI_BLEND_ONE;
    b.dst = b.dst_alpha = RHI_BLEND_ZERO;
    b.op = b.op_alpha = RHI_BLEND_OP_ADD;
    b.write_mask = RHI_WRITE_ALL;
    g_opaque = rhi_blend_state_create(&b);
    b.enable = 1;
    b.src = RHI_BLEND_SRC_ALPHA;
    b.dst = RHI_BLEND_INV_SRC_ALPHA;
    g_alpha = rhi_blend_state_create(&b);
    memset(&d, 0, sizeof d);
    d.depth_func = RHI_CMP_LESS_EQUAL;
    d.stencil_read_mask = d.stencil_write_mask = 0xFF;
    d.front.fail = d.front.depth_fail = d.front.pass = RHI_STENCIL_KEEP;
    d.front.func = RHI_CMP_ALWAYS;
    d.back = d.front;
    g_doff = rhi_depth_state_create(&d);
    d.depth_enable = 1;
    g_dtest = rhi_depth_state_create(&d);
    d.depth_write = 1;
    g_dwrite = rhi_depth_state_create(&d);
    d.depth_enable = d.depth_write = 0;
    d.stencil_enable = 1;
    d.front.pass = RHI_STENCIL_REPLACE;
    d.back = d.front;
    g_mark = rhi_depth_state_create(&d);
    d.front.pass = RHI_STENCIL_KEEP;
    d.front.func = RHI_CMP_EQUAL;
    d.back = d.front;
    g_marked = rhi_depth_state_create(&d);
    memset(&r, 0, sizeof r);
    r.fill = RHI_FILL_SOLID;
    r.cull = RHI_CULL_NONE;
    r.depth_clip = 1;
    r.scissor = 1;
    g_rs = rhi_raster_state_create(&r);
    memset(&s, 0, sizeof s);
    s.filter = RHI_FILTER_POINT;
    s.address_u = s.address_v = s.address_w = RHI_ADDRESS_CLAMP;
    s.compare = RHI_CMP_NEVER;
    s.max_lod = 1000.0f;
    g_smp = rhi_sampler_create(&s);
    memset(&id, 0, sizeof id);
    id.width = id.height = 2;
    id.depth = id.mip_levels = id.samples = 1;
    id.format = RHI_FORMAT_B4G4R4A4_UNORM;
    id.bind = RHI_BIND_SAMPLED;
    sd.data = four;
    sd.row_pitch = 4;
    sd.slice_pitch = 8;
    img4 = rhi_image_create(&id, &sd);
    tex4 = img4 ? rhi_view_create(img4, RHI_VIEW_SAMPLED, NULL) : NULL;
    memset(&t, 0, sizeof t);
    if (!tex4 || !make(&t)) {
        printf("the targets could not be made\n");
        return 1;
    }

    /* Several frames alike, so a pass's depth is learnt to be unwritten and
     * is kept unstored; then the picture. */
    for (i = 0; i < FRAMES_DRAWN; i++) {
        memset(&q, 0, sizeof q);
        scene(&t, tex4, 0, i, &q);
        counted = rhi_occlusion_result(&q, &n) == 0;
    }
    dump(f, &t, got);
    for (i = 0; i < LAYERS; i++) {
        const uint8_t *p = got + (size_t)i * W * H * 4;
        float s1 = 0.1f * (float)i;
        printf("-- layer %d\n", i);
        check(near_px(px(p, -0.70f + s1, -0.70f), 255, 0, 0), "the front rectangle, moved for its view");
        check(near_px(px(p, 0.35f + s1, 0.30f), 0, 0, 255), "the one behind it, where it is not covered");
        check(near_px(px(p, -0.10f, -0.10f), 255, 0, 255), "the visibility test's own");
        check(near_px(px(p, 0.0f, 0.88f), 255 * 128 / 255 + 13, 128 + 25, 128 + 38), "blended over the clear");
        check(near_px(px(p, 0.62f + 0.05f * (float)i, -0.70f), 0, 255, 255), "drawn where the stencil is marked");
        check(!near_px(px(p, 0.40f + 0.05f * (float)i, -0.70f), 0, 255, 255), "and nowhere else");
        check(near_px(px(p, -0.95f, 0.65f), 255, 255, 0) || near_px(px(p, -0.95f, 0.95f), 255, 255, 0) ||
              near_px(px(p, -0.65f, 0.65f), 255, 255, 0), "the side list's second drawing, sampled");
        check(near_px(px(p, 0.65f, 0.65f), 255, 0, 0), "a 4-bit texture's red");
        check(near_px(px(p, 0.95f, 0.65f), 0, 255, 0), "... green");
        check(near_px(px(p, 0.65f, 0.95f), 0, 0, 255), "... blue");
        check(near_px(px(p, 0.95f, 0.95f), 255, 255, 255), "... white");
    }
    printf("-- visibility: %s, %u samples\n", counted ? "counted" : "not counted", (unsigned)n);
    check(counted && n > 0, "the visibility test counted");
    if (f)
        fwrite(&n, 1, sizeof n, f);

    /* Two layers of the three: the third left as it was. */
    memcpy(got, got + (size_t)2 * W * H * 4, (size_t)W * H * 4);
    {
        uint8_t *was = malloc((size_t)W * H * 4);
        if (!was)
            return 1;
        memcpy(was, got, (size_t)W * H * 4);
        for (i = 0; i < 5; i++)
            scene(&t, tex4, 2, i + 1, NULL);
        dump(f, &t, got);
        check(!memcmp(was, got + (size_t)2 * W * H * 4, (size_t)W * H * 4), "a view past the limit left alone");
        free(was);
    }
    /* Targets made again and again: the framebuffers made with the old
     * views go with them. */
    for (i = 0; i < 12; i++) {
        drop(&t);
        if (!make(&t)) {
            check(0, "the targets made again");
            break;
        }
        /* dynamic resolution: part of the target */
        rhi_image_set_render_extent(t.c, (uint32_t)(W - i * 8), (uint32_t)(H - i * 4));
        rhi_image_set_render_extent(t.d, (uint32_t)(W - i * 8), (uint32_t)(H - i * 4));
        scene(&t, tex4, 0, i, NULL);
        scene(&t, tex4, 2, i, NULL);
        rhi_vulkan_set_view_limit(0);
    }
    rhi_image_set_render_extent(t.c, 0, 0);
    rhi_image_set_render_extent(t.d, 0, 0);
    scene(&t, tex4, 0, 3, NULL);
    dump(f, &t, got);
    drop(&t);
    rhi_view_destroy(tex4);
    rhi_image_destroy(img4);
    rhi_device_destroy();
    if (f)
        fclose(f);
    printf("%s\n", g_failed ? "FAILED" : "all passed");
    return g_failed ? 1 : 0;
}
