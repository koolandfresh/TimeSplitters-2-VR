/*
 * d3d8_haze.c -- heat haze drawn by the renderer: the air over a flame, a
 * burning body or a hot barrel, shimmering.
 *
 * A title's own haze is usually 2D: TimeSplitters 2 heats cells of a coarse
 * grid over its screen (10 by 9 of 640x480) wherever a flame projects, and
 * bends each hot cell from a copy of the screen. Through a headset's wide
 * culling camera one of those cells is some 30 degrees of the view, the copy
 * is a quarter of an eye's pixels, and the bend moves in whole console
 * pixels: rectangles of blocky smear. Here each hot spot the title hands
 * over (xbox_D3D8DrawHaze) is a soft patch of shimmer at its point in the
 * world, rising above it, in each eye through that eye's own matrix (as
 * d3d8_lights.c draws its glows), hidden where the scene is in
 * front of it, and bending that eye's own picture -- copied whole first,
 * since a pass cannot read the target it draws into -- by a smooth wave
 * worked out for every pixel. What is nearer than the world's near plane
 * (the gun's slice, the HUD) is neither bent nor pulled into the bend.
 *
 * The copy covers only the part of each eye the patches can reach
 * (scissored), and is made only when there is a patch to draw. Without a
 * headset there is one view, the title's, as in the lights' pass.
 */
#include "d3d8_internal.h"
#include "vr/vr_engine.h"
#include "xbox_vr.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_HAZE 32

typedef struct {
    float eye_m[8][4];          /* each eye's clip = M p: rows, the left eye's first */
    float eye_z[2][4];          /* z = a w + b: a, b; |w row| (world units to w) */
    float eye_pos[2][4];        /* where each eye is, in the world */
    float screen[4];            /* the part drawn into: width, height; the copy's whole: 1/width, 1/height */
    float cam_r[4], cam_u[4];   /* the camera's right and up */
    float misc[4];              /* seconds, the depth under which a pixel is not the world's, patches,
                                 * the bend's size (of a patch's radius in pixels) */
    float a[MAX_HAZE][4];       /* position, radius */
    float b[MAX_HAZE][4];       /* strength */
} HazeConstants;

static const char kSource[] =
    "cbuffer Haze : register(b7) {\n"
    "    float4 eyeM[8];\n"
    "    float4 eyeZ[2];\n"
    "    float4 eyePos[2];\n"
    "    float4 screen;\n"
    "    float4 camR;\n"
    "    float4 camU;\n"
    "    float4 misc;\n"
    "    float4 hazeA[32];\n"
    "    float4 hazeB[32];\n"
    "};\n"
    "SamplerState linearS : register(s10);\n"
    "#ifdef __spirv__\n"
    "Texture2DArray<float> depthTex : register(t9);\n"
    "Texture2DArray<float4> copyTex : register(t10);\n"
    "float scene_depth(float2 px, uint e) { return depthTex.Load(int4(int2(px), (int)e, 0)); }\n"
    "float3 copy_at(float2 uv, uint e) { return copyTex.SampleLevel(linearS, float3(uv, (float)e), 0).rgb; }\n"
    "#define VIEW_IN , uint vrView : SV_ViewID\n"
    "#define VIEW_OF vrView\n"
    "#else\n"
    "Texture2D<float> depthTex : register(t9);\n"
    "Texture2D<float4> copyTex : register(t10);\n"
    "float scene_depth(float2 px, uint e) { return depthTex.Load(int3(int2(px), 0)); }\n"
    "float3 copy_at(float2 uv, uint e) { return copyTex.SampleLevel(linearS, uv, 0).rgb; }\n"
    "#define VIEW_IN\n"
    "#define VIEW_OF 0u\n"
    "#endif\n"
    "Texture2D<float4> sceneTex : register(t11);\n"
    /* The copy: one eye's layer of the scene into the same layer of the copy. */
    "float4 vs_copy(uint id : SV_VertexID) : SV_Position {\n"
    "    float2 c = float2((id << 1) & 2, id & 2);\n"
    "    return float4(c * float2(2, -2) + float2(-1, 1), 0.5, 1);\n"
    "}\n"
    "float4 ps_copy(float4 pos : SV_Position) : SV_Target {\n"
    "    return sceneTex.Load(int3(int2(pos.xy), 0));\n"
    "}\n"
    "static const float2 kCorner[6] = { float2(-1, -1), float2(1, -1), float2(1, 1),\n"
    "                                   float2(-1, -1), float2(1, 1), float2(-1, 1) };\n"
    "float4 to_clip(float3 p, uint e) {\n"
    "    uint b = e * 4u;\n"
    "    float4 q = float4(p, 1);\n"
    "    return float4(dot(eyeM[b], q), dot(eyeM[b + 1u], q), dot(eyeM[b + 2u], q), dot(eyeM[b + 3u], q));\n"
    "}\n"
    "float scene_w(float d, uint e) {\n"
    "    float den = d - eyeZ[e].x;\n"
    "    float w = abs(den) < 1e-9 ? 1e30 : eyeZ[e].y / den;\n"
    "    return w > 0.0 ? w : 1e30;\n"
    "}\n"
    "struct HOut {\n"
    "    float4 pos : SV_Position;\n"
    "    float2 uv : TEXCOORD0;\n"
    "    nointerpolation float4 info : TEXCOORD1;\n"   /* the patch's w, its radius in w, strength, radius in pixels */
    "    nointerpolation uint eye : TEXCOORD2;\n"
    "    nointerpolation float seed : TEXCOORD3;\n"
    "};\n"
    /* A patch over the hot spot, facing the camera, taller than wide and
     * mostly above it (hot air rises), in front of it by half its radius so
     * the flame's own body does not hide it. */
    "HOut vs_haze(uint id : SV_VertexID VIEW_IN) {\n"
    "    HOut o;\n"
    "    uint view = VIEW_OF, e = min(view, 1u), g = id / 6u;\n"
    "    float2 c = kCorner[id % 6u];\n"
    "    float4 A = hazeA[g];\n"
    "    float R = A.w;\n"
    /* Radius 0: heat at the viewer (the player on fire) -- the whole view,
     * the shimmer made round its edges and below (ps_haze), no depth. */
    "    if (R <= 0.0) {\n"
    "        o.pos = view < 2u && hazeB[g].x > 0.0 ? float4(c, 0.5, 1.0) : float4(0, 0, 0, 0);\n"
    "        o.uv = c;\n"
    "        o.info = float4(0.0, -1.0, hazeB[g].x, 0.12 * screen.x);\n"
    "        o.eye = e;\n"
    "        o.seed = 0.37;\n"
    "        return o;\n"
    "    }\n"
    "    float3 mid = A.xyz + camU.xyz * (0.5 * R);\n"
    "    float3 d = eyePos[e].xyz - mid;\n"
    "    float dist = max(length(d), 1e-4);\n"
    "    float3 front = mid + d / dist * min(0.5 * R, 0.3 * dist);\n"
    "    float4 clip = to_clip(front + c.x * camR.xyz * R + c.y * camU.xyz * (1.4 * R), e);\n"
    "    float4 cc = to_clip(front, e), cr = to_clip(front + camR.xyz * R, e);\n"
    "    float rpx = cc.w > 1e-3 && cr.w > 1e-3 ? abs(cr.x / cr.w - cc.x / cc.w) * 0.5 * screen.x : 0.0;\n"
    "    o.pos = view < 2u && hazeB[g].x > 0.0 && cc.w > 1e-3 ? clip : float4(0, 0, 0, 0);\n"
    "    o.uv = c;\n"
    /* A patch that would cover much of the view (something hot at the
     * face) fades out: whole up to a radius of 18% of the picture's width,
     * gone by 30%. */
    "    float big = saturate((0.30 * screen.x - rpx) / (0.12 * screen.x));\n"
    "    o.info = float4(cc.w, R * eyeZ[e].z, hazeB[g].x * big, rpx);\n"
    "    o.eye = e;\n"
    "    o.seed = frac(dot(A.xyz, float3(0.137, 0.271, 0.419)));\n"
    "    return o;\n"
    "}\n"
    /* The picture behind the patch, shifted by a wave that rises and wanders:
     * a few sines through each other, smooth at every pixel. Strongest low
     * in the patch, by the flame, none at its rim; none where the scene is
     * in front of the hot spot (fading over its radius), none on the gun or
     * the HUD, and nothing of theirs pulled in. Mixed over the picture by
     * how much. */
    "float4 ps_haze(HOut i) : SV_Target {\n"
    "    uint e = i.eye;\n"
    "    float2 q = i.uv;\n"
    "    bool atme = i.info.y < 0.0;\n"
    "    float m;\n"
    "    if (atme) {\n"
    /* Round the view: from about halfway out to the edges, most below
     * (flames climb from beneath), a little across the top. */
    "        m = smoothstep(0.3, 1.05, length(q * float2(0.85, 1.0)));\n"
    "        m *= 0.3 + 0.7 * saturate(0.5 - 0.5 * q.y);\n"
    "    } else {\n"
    "        float r = length(q * float2(1.0, 0.85));\n"
    "        m = saturate(1.0 - r);\n"
    "        m = m * m * (3.0 - 2.0 * m);\n"
    "        m *= saturate(1.2 - 0.35 * (q.y + 1.0));\n"
    "    }\n"
    "    if (m <= 0.002) discard;\n"
    "    float sd = scene_depth(i.pos.xy, e);\n"
    "    if (sd < misc.y) discard;\n"
    "    float ws = scene_w(sd, e);\n"
    "    float fade = atme ? 1.0 : saturate((ws - (i.info.x - i.info.y)) / max(i.info.y, 1e-4));\n"
    "    float k = m * fade * i.info.z;\n"
    "    if (k <= 0.002) discard;\n"
    "    float t = misc.x + i.seed * 17.0;\n"
    "    float2 p = q * float2(2.2, 1.5) + float2(0.0, -t * 1.6);\n"
    "    float2 n = float2(sin(p.y * 7.0 + sin(p.x * 3.1 + t * 2.3) * 1.7) +\n"
    "                      0.5 * sin(p.y * 13.0 - t * 4.1 + p.x * 5.0),\n"
    "                      cos(p.x * 6.3 + sin(p.y * 4.7 - t * 1.9) * 1.4) +\n"
    "                      0.5 * cos(p.x * 11.0 + t * 3.7 - p.y * 6.0)) * (1.0 / 1.5);\n"
    "    float amp = clamp(i.info.w * misc.w, 0.0, 8.0) * k;\n"
    "    float2 px = clamp(i.pos.xy + n * amp, float2(0.5, 0.5), screen.xy - 0.5);\n"
    "    if (scene_depth(px, e) < misc.y) px = i.pos.xy;\n"
    "    return float4(copy_at(px * screen.zw, e), min(k * 1.1, 0.9));\n"
    "}\n";

static struct {
    int             tried, failed;
    RhiShader      *copy_vs, *copy_ps, *haze_vs, *haze_ps;
    RhiBuffer      *cb;
    RhiBlendState  *mix, *opaque;
    RhiDepthState  *depth;
    RhiRasterState *raster;
    RhiSampler     *linear;
    /* The copy of the scene: its image, a target view of each layer and a
     * sampled view of them all, remade when the scene's size, format or
     * layers change. */
    RhiImage       *img;
    RhiView        *rtv[2], *srv;
    uint32_t        w, h, layers;
    RhiFormat       format;
} g;

static RhiShader *compile(uint32_t stage, const char *entry, const char *target)
{
    RhiShaderSource src;
    RhiShader *s;
    char err[2048];

    memset(&src, 0, sizeof src);
    src.hlsl = kSource;
    src.len = sizeof kSource - 1;
    src.name = "haze";
    src.entry = entry;
    src.target = target;
    err[0] = 0;
    s = rhi_shader_create(stage, &src, err, sizeof err);
    if (!s)
        fprintf(stderr, "[D3D8] haze: the %s shader: %s\n", entry, err[0] ? err : "failed");
    return s;
}

static int create(void)
{
    RhiBufferDesc bd;
    RhiBlendDesc bl;
    RhiDepthDesc ds;
    RhiRasterDesc rd;
    RhiSamplerDesc sd;

    if (g.failed) return 0;
    if (g.tried) return 1;
    g.tried = 1;
    g.failed = 1;
    if (!rhi_device_ready())
        return 0;
    if (!(g.copy_vs = compile(RHI_STAGE_VERTEX, "vs_copy", "vs_4_0")) ||
        !(g.copy_ps = compile(RHI_STAGE_PIXEL, "ps_copy", "ps_4_0")) ||
        !(g.haze_vs = compile(RHI_STAGE_VERTEX, "vs_haze", "vs_4_0")) ||
        !(g.haze_ps = compile(RHI_STAGE_PIXEL, "ps_haze", "ps_4_0")))
        return 0;
    memset(&bd, 0, sizeof bd);
    bd.size = sizeof(HazeConstants);
    bd.usage = RHI_USAGE_DYNAMIC;
    bd.bind = RHI_BIND_UNIFORM;
    bd.cpu_access = RHI_CPU_WRITE;
    if (!(g.cb = rhi_buffer_create(&bd, NULL)))
        return 0;
    memset(&bl, 0, sizeof bl);
    bl.enable = 1;
    bl.src = RHI_BLEND_SRC_ALPHA;
    bl.dst = RHI_BLEND_INV_SRC_ALPHA;
    bl.op = bl.op_alpha = RHI_BLEND_OP_ADD;
    bl.src_alpha = RHI_BLEND_ZERO;
    bl.dst_alpha = RHI_BLEND_ONE;
    bl.write_mask = RHI_WRITE_R | RHI_WRITE_G | RHI_WRITE_B;
    if (!(g.mix = rhi_blend_state_create(&bl)))
        return 0;
    memset(&bl, 0, sizeof bl);
    bl.src = bl.src_alpha = RHI_BLEND_ONE;
    bl.dst = bl.dst_alpha = RHI_BLEND_ZERO;
    bl.op = bl.op_alpha = RHI_BLEND_OP_ADD;
    bl.write_mask = RHI_WRITE_R | RHI_WRITE_G | RHI_WRITE_B | RHI_WRITE_A;
    if (!(g.opaque = rhi_blend_state_create(&bl)))
        return 0;
    memset(&ds, 0, sizeof ds);
    if (!(g.depth = rhi_depth_state_create(&ds)))
        return 0;
    memset(&rd, 0, sizeof rd);
    rd.fill = RHI_FILL_SOLID;
    rd.cull = RHI_CULL_NONE;
    rd.depth_clip = 1;
    rd.scissor = 1;
    if (!(g.raster = rhi_raster_state_create(&rd)))
        return 0;
    memset(&sd, 0, sizeof sd);
    sd.filter = RHI_FILTER_LINEAR;
    sd.address_u = sd.address_v = sd.address_w = RHI_ADDRESS_CLAMP;
    sd.max_lod = 1000.0f;
    if (!(g.linear = rhi_sampler_create(&sd)))
        return 0;
    g.failed = 0;
    fprintf(stderr, "[D3D8] haze: drawn by the renderer (each hot spot's own shimmer)\n");
    return 1;
}

/* The copy, (re)made to match the scene image. */
static int copy_ready(RhiImage *scene, uint32_t layers)
{
    RhiImageDesc d;
    RhiViewDesc vd;
    uint32_t i, n = layers > 1 ? 2u : 1u;

    rhi_image_get_desc(scene, &d);
    if (g.img && g.w == d.width && g.h == d.height && g.layers == n && g.format == d.format)
        return 1;
    for (i = 0; i < 2; i++) {
        rhi_view_destroy(g.rtv[i]);
        g.rtv[i] = NULL;
    }
    rhi_view_destroy(g.srv);
    g.srv = NULL;
    rhi_image_destroy(g.img);
    g.img = NULL;
    d.type = RHI_IMAGE_2D;
    d.depth = n;
    d.mip_levels = 1;
    d.samples = 1;
    d.sample_quality = 0;
    d.render_samples = 0;
    d.usage = RHI_USAGE_DEFAULT;
    d.bind = RHI_BIND_SAMPLED | RHI_BIND_RENDER_TARGET;
    d.cpu_access = 0;
    d.cube = 0;
    if (!(g.img = rhi_image_create(&d, NULL)))
        return 0;
    for (i = 0; i < n; i++) {
        memset(&vd, 0, sizeof vd);
        vd.format = d.format;
        vd.dim = n > 1 ? RHI_VIEW_DIM_2D_ARRAY : RHI_VIEW_DIM_2D;
        vd.mip_count = 1;
        vd.base_layer = i;
        vd.layer_count = 1;
        if (!(g.rtv[i] = rhi_view_create(g.img, RHI_VIEW_RENDER_TARGET, &vd)))
            return 0;
    }
    /* Read as an array on Vulkan (the shader's Texture2DArray, one layer
     * without a headset), as a plain 2D image on D3D11. */
    memset(&vd, 0, sizeof vd);
    vd.format = d.format;
    vd.dim = n > 1 || strcmp(rhi_backend_name(), "vulkan") == 0 ? RHI_VIEW_DIM_2D_ARRAY : RHI_VIEW_DIM_2D;
    vd.mip_count = 1;
    vd.layer_count = n;
    if (!(g.srv = rhi_view_create(g.img, RHI_VIEW_SAMPLED, &vd)))
        return 0;
    g.w = d.width;
    g.h = d.height;
    g.layers = n;
    g.format = d.format;
    fprintf(stderr, "[D3D8] haze: a %ux%u copy of the scene, %u layer(s)\n", g.w, g.h, n);
    return 1;
}

/* out = a * b, column-vector 4x4 matrices stored by rows. */
static void mat_mul(float out[16], const float a[16], const float b[16])
{
    float t[16];
    int r, c, k;

    for (r = 0; r < 4; r++)
        for (c = 0; c < 4; c++) {
            float s = 0.0f;
            for (k = 0; k < 4; k++)
                s += a[r * 4 + k] * b[k * 4 + c];
            t[r * 4 + c] = s;
        }
    memcpy(out, t, sizeof t);
}

/* One eye's rows, depth mapping and position from its clip matrix M
 * (column vectors, by rows), as d3d8_lights.c's eye_setup. */
static int eye_setup(HazeConstants *c, int e, const float m[16])
{
    const float *zr = m + 8, *wr = m + 12, *r0 = m, *r1 = m + 4, *r3 = m + 12;
    int i, big = 0;
    double a, det, q0, q1, q3;

    for (i = 0; i < 4; i++)
        memcpy(c->eye_m[e * 4 + i], m + i * 4, 4 * sizeof(float));
    for (i = 1; i < 3; i++)
        if (fabsf(wr[i]) > fabsf(wr[big]))
            big = i;
    if (fabsf(wr[big]) < 1e-12f)
        return 0;
    a = (double)zr[big] / wr[big];
    c->eye_z[e][0] = (float)a;
    c->eye_z[e][1] = (float)((double)zr[3] - a * wr[3]);
    c->eye_z[e][2] = sqrtf(wr[0] * wr[0] + wr[1] * wr[1] + wr[2] * wr[2]);
    det = (double)r0[0] * (r1[1] * r3[2] - r1[2] * r3[1]) - (double)r0[1] * (r1[0] * r3[2] - r1[2] * r3[0]) +
          (double)r0[2] * (r1[0] * r3[1] - r1[1] * r3[0]);
    if (fabs(det) < 1e-30)
        return 0;
    q0 = -r0[3]; q1 = -r1[3]; q3 = -r3[3];
    c->eye_pos[e][0] = (float)((q0 * (r1[1] * r3[2] - r1[2] * r3[1]) - r0[1] * (q1 * r3[2] - r1[2] * q3) +
                                r0[2] * (q1 * r3[1] - r1[1] * q3)) / det);
    c->eye_pos[e][1] = (float)((r0[0] * (q1 * r3[2] - r1[2] * q3) - q0 * (r1[0] * r3[2] - r1[2] * r3[0]) +
                                r0[2] * (r1[0] * q3 - q1 * r3[0])) / det);
    c->eye_pos[e][2] = (float)((r0[0] * (r1[1] * q3 - q1 * r3[1]) - r0[1] * (r1[0] * q3 - q1 * r3[0]) +
                                q0 * (r1[0] * r3[1] - r1[1] * r3[0])) / det);
    c->eye_pos[e][3] = 1.0f;
    return 1;
}

/* The part of eye e's picture the patches can cover (pixels, padded), as
 * the vertex shader places them; 0 when none can be seen. */
static int patch_bounds(const HazeConstants *c, int e, int count, unsigned w, unsigned h, RhiRect *out)
{
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    int i, k, any = 0;

    for (i = 0; i < count; i++) {
        const float *A = c->a[i];
        float R = A[3], mid[3], d[3], dist, pull, front[3];
        if (!(c->b[i][0] > 0.0f))
            continue;
        if (!(R > 0.0f)) {
            /* Heat at the viewer: round the whole view. */
            out->left = out->top = 0;
            out->right = (int32_t)w;
            out->bottom = (int32_t)h;
            return 1;
        }
        for (k = 0; k < 3; k++)
            mid[k] = A[k] + c->cam_u[k] * 0.5f * R;
        for (k = 0; k < 3; k++)
            d[k] = c->eye_pos[e][k] - mid[k];
        dist = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (dist < 1e-4f)
            dist = 1e-4f;
        pull = 0.5f * R < 0.3f * dist ? 0.5f * R : 0.3f * dist;
        for (k = 0; k < 3; k++)
            front[k] = mid[k] + d[k] / dist * pull;
        for (k = 0; k < 4; k++) {
            float cx = (k & 1) ? 1.0f : -1.0f, cy = (k & 2) ? 1.0f : -1.0f, p[4], cl[4];
            int r, j;
            for (j = 0; j < 3; j++)
                p[j] = front[j] + cx * c->cam_r[j] * R + cy * c->cam_u[j] * 1.4f * R;
            p[3] = 1.0f;
            for (r = 0; r < 4; r++)
                cl[r] = c->eye_m[e * 4 + r][0] * p[0] + c->eye_m[e * 4 + r][1] * p[1] +
                        c->eye_m[e * 4 + r][2] * p[2] + c->eye_m[e * 4 + r][3];
            if (cl[3] <= 1e-3f) {
                /* A corner behind the eye: the whole picture. */
                out->left = out->top = 0;
                out->right = (int32_t)w;
                out->bottom = (int32_t)h;
                return 1;
            }
            {
                float px = (cl[0] / cl[3] * 0.5f + 0.5f) * (float)w;
                float py = (0.5f - cl[1] / cl[3] * 0.5f) * (float)h;
                if (px < x0) x0 = px;
                if (px > x1) x1 = px;
                if (py < y0) y0 = py;
                if (py > y1) y1 = py;
                any = 1;
            }
        }
    }
    if (!any)
        return 0;
    /* Padded by the most a pixel can be bent from (8) and a little. */
    x0 -= 16.0f; y0 -= 16.0f; x1 += 16.0f; y1 += 16.0f;
    if (x1 <= 0.0f || y1 <= 0.0f || x0 >= (float)w || y0 >= (float)h)
        return 0;
    out->left = x0 < 0.0f ? 0 : (int32_t)x0;
    out->top = y0 < 0.0f ? 0 : (int32_t)y0;
    out->right = x1 > (float)w ? (int32_t)w : (int32_t)x1 + 1;
    out->bottom = y1 > (float)h ? (int32_t)h : (int32_t)y1 + 1;
    return out->right > out->left && out->bottom > out->top;
}

static double haze_seconds(void)
{
    static clock_t start;
    static int have;
    clock_t now = clock();

    if (!have) {
        start = now;
        have = 1;
    }
    return (double)(now - start) / (double)CLOCKS_PER_SEC;
}

int d3d8_haze_draw(const float view_rv[16], const float proj_rv[16], const float right[3],
                   const float up[3], const XboxD3D8Haze *haze, int count)
{
    static HazeConstants c;
    RhiView *rtv, *depth, *none = NULL, *scene_layer;
    RhiOutputState saved;
    const char *tag;
    RhiViewport vp;
    RhiRect box[2];
    unsigned w, h;
    int layers, i, r, col, eyes, n, e, seen[2];
    float title[16], vcv[16], pcv[16], k[48], m[16], bf[4] = { 1, 1, 1, 1 };
    void *mapped;

    if (!haze || count <= 0 || !create())
        return 0;
    if (!d3d8_lights_target(&rtv, &depth, &w, &h, &layers, 0))
        return 0;
    if (count > MAX_HAZE)
        count = MAX_HAZE;
    for (r = 0; r < 4; r++)
        for (col = 0; col < 4; col++) {
            vcv[r * 4 + col] = view_rv[col * 4 + r];
            pcv[r * 4 + col] = proj_rv[col * 4 + r];
        }
    mat_mul(title, pcv, vcv);
    memset(&c, 0, sizeof c);
    eyes = layers > 1 && vr_core_eye_clip(pcv, VR_EYES_WORLD, NULL, k);
    for (i = 0; i < 2; i++) {
        if (eyes)
            mat_mul(m, k + i * 16, title);
        else
            memcpy(m, title, sizeof m);
        if (!eye_setup(&c, i, m))
            return 0;
    }
    memcpy(c.cam_r, right, 3 * sizeof(float));
    memcpy(c.cam_u, up, 3 * sizeof(float));
    for (i = 0; i < count; i++) {
        float s = haze[i].strength;
        memcpy(c.a[i], haze[i].pos, 3 * sizeof(float));
        c.a[i][3] = haze[i].radius;
        c.b[i][0] = s < 0.0f ? 0.0f : s > 1.0f ? 1.0f : s;
    }
    n = layers > 1 ? 2 : 1;
    seen[0] = patch_bounds(&c, 0, count, w, h, &box[0]);
    seen[1] = n > 1 && patch_bounds(&c, 1, count, w, h, &box[1]);
    if (!seen[0] && !seen[1])
        return 1;                       /* nothing of it in view */
    {
        /* What is nearer than the world's near plane (the gun's slice, the
         * HUD's 2D) is left alone: as the lights' late pass decides it. */
        float zcut = 0.0f;
        for (i = 0; i < 2; i++) {
            float a = c.eye_z[i][0], b = c.eye_z[i][1];
            float z = a > 0.0f && b < 0.0f ? a * (1.0f - 1.0f / 1.02f) : 0.0f;
            if (!i || z < zcut)
                zcut = z;
        }
        c.misc[1] = zcut;
    }
    c.misc[0] = (float)fmod(haze_seconds(), 1000.0);
    c.misc[2] = (float)count;
    c.misc[3] = 0.06f;                  /* the bend: up to 6% of a patch's radius, at most 8 pixels */
    /* The lights first, so what is bent has them. */
    d3d8_lights_flush("a heat haze");
    if (!copy_ready(rhi_view_image(rtv), (uint32_t)layers))
        return 0;
    c.screen[0] = (float)w;
    c.screen[1] = (float)h;
    c.screen[2] = 1.0f / (float)g.w;
    c.screen[3] = 1.0f / (float)g.h;
    if (!(mapped = rhi_buffer_map(g.cb, RHI_MAP_WRITE_DISCARD)))
        return 0;
    memcpy(mapped, &c, sizeof c);
    rhi_buffer_unmap(g.cb);

    tag = rhi_pass_tag("the heat haze");       /* the GPU's time by pass */
    rhi_output_save(&saved);
    vp.x = vp.y = 0.0f;
    vp.width = (float)w;
    vp.height = (float)h;
    vp.min_depth = 0.0f;
    vp.max_depth = 1.0f;
    rhi_set_vertex_layout(NULL);
    rhi_set_topology(RHI_TOPOLOGY_TRIANGLES);
    rhi_set_depth_state(g.depth, 0);
    rhi_set_raster_state(g.raster);
    /* Each eye's picture, where the patches can reach, into the copy. */
    rhi_set_shader(RHI_STAGE_VERTEX, g.copy_vs);
    rhi_set_shader(RHI_STAGE_PIXEL, g.copy_ps);
    rhi_set_blend_state(g.opaque, bf, 0xFFFFFFFF);
    for (e = 0; e < n; e++) {
        if (!seen[e])
            continue;
        scene_layer = xbox_D3D8VrSceneLayerView(e, NULL, NULL);
        if (!scene_layer)
            continue;
        rhi_set_render_target(g.rtv[e], NULL);
        rhi_set_viewports(1, &vp);
        rhi_set_scissor(&box[e]);
        rhi_set_textures(11, 1, &scene_layer);
        rhi_draw(3, 0);
        rhi_set_textures(11, 1, &none);
    }
    /* The patches, onto the scene, both eyes at once where it is layered. */
    {
        RhiRect all;
        all.left = 0;
        all.top = 0;
        all.right = (int32_t)w;
        all.bottom = (int32_t)h;
        rhi_set_render_target(rtv, NULL);
        rhi_set_viewports(1, &vp);
        rhi_set_scissor(&all);
    }
    rhi_set_uniform_buffers(RHI_STAGE_VERTEX, 7, 1, &g.cb);
    rhi_set_uniform_buffers(RHI_STAGE_PIXEL, 7, 1, &g.cb);
    rhi_set_textures(9, 1, &depth);
    rhi_set_textures(10, 1, &g.srv);
    rhi_set_samplers(10, 1, &g.linear);
    rhi_set_shader(RHI_STAGE_VERTEX, g.haze_vs);
    rhi_set_shader(RHI_STAGE_PIXEL, g.haze_ps);
    rhi_set_blend_state(g.mix, bf, 0xFFFFFFFF);
    rhi_draw((uint32_t)(6 * count), 0);
    rhi_set_textures(9, 1, &none);
    rhi_set_textures(10, 1, &none);
    rhi_output_restore(&saved);
    rhi_pass_tag(tag);
    {
        static int said;
        if (!said++)
            fprintf(stderr, "[D3D8] haze: first drawn, %d hot spot(s), %ux%u, %d layer(s)%s\n", count, w, h,
                    layers, eyes ? ", each eye's matrix" : "");
    }
    return 1;
}
