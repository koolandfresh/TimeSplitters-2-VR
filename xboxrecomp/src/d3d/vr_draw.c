/*
 * vr_draw.c -- the GPU side of the VR panels (src/vr/vr_internal.h).
 *
 *   vr_draw_hud    the HUD pass's target onto the HUD panel's image. The
 *                  title drew its HUD over transparent black, but its own
 *                  blending leaves destination alpha whatever it leaves, so
 *                  alpha is rebuilt from what was drawn: the larger of the
 *                  alpha written and the brightest channel. The colour is
 *                  already "premultiplied" by having been drawn over black,
 *                  which is how the compositor takes a layer by default.
 *
 *   vr_draw_menu   the VR menu (both sticks clicked), as quads: see "the VR
 *                  menu" below.
 *
 *   vr_draw_wheel  the weapon select: the hand wheel (a ring of wedges, as in
 *                  Half-Life: Alyx), as the menu's quads: see "the hand
 *                  wheel" below.
 *
 * Both are drawn the way the overlay is (d3d8_overlay.c): their own shaders
 * and states, constants in b7, the font in t8 read with Load, no vertex
 * buffer, the output state put back afterwards.
 */
#include "d3d8_internal.h"
#include "vr/vr_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const uint8_t *d3d8_overlay_glyphs(void);

#define RUNS      40
#define RUN_CHARS 32

/* The panels' constant buffer (b7, g.cb): the HUD, lens, beam and
 * vignette passes each lay their own constants over it; its size is this
 * struct's, the old five-wedge wheel's (replaced by the hand wheel, which
 * is drawn with the menu's quads). */
typedef struct {
    float head[4];                  /* highlighted wedge, runs, -, - */
    float wedge[XBOX_VR_WHEEL_KINDS][4];    /* rgb, has items */
    float run_pos[RUNS][4];         /* centre uv, glyph height in uv, chars */
    float run_col[RUNS][4];
    uint32_t run_txt[RUNS][RUN_CHARS];
} WheelConstants;

static const char kHud[] =
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VSOut vs_main(uint id : SV_VertexID) {\n"
    "    float2 c = float2((id << 1) & 2, id & 2);\n"
    "    VSOut o;\n"
    "    o.pos = float4(c * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "    o.uv = c;\n"
    "    return o;\n"
    "}\n"
    "Texture2D<float4> src : register(t8);\n"
    "SamplerState smp : register(s8);\n"
    "float4 ps_main(VSOut i) : SV_Target {\n"
    "    float4 c = src.Sample(smp, i.uv);\n"
    "    float a = saturate(max(c.a * (max(c.r, max(c.g, c.b)) > 0.02 ? 1.0 : 0.0),\n"
    "                           max(c.r, max(c.g, c.b)) * 1.6));\n"
    "    return float4(c.rgb, a);\n"
    "}\n";

/* The scope's lens: the scene's third layer (src/vr, "the scope") in a
 * disc, with the title's red dot and fine cross hairs, darkened towards the
 * rim; outside the disc nothing (premultiplied alpha). The layer was drawn
 * square in tan space over its whole size, so the whole of it fills the
 * disc's square. */
static const char kLens[] =
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VSOut vs_main(uint id : SV_VertexID) {\n"
    "    float2 c = float2((id << 1) & 2, id & 2);\n"
    "    VSOut o;\n"
    "    o.pos = float4(c * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "    o.uv = c;\n"
    "    return o;\n"
    "}\n"
    "Texture2D<float4> src : register(t8);\n"
    "SamplerState smp : register(s8);\n"
    "float4 ps_main(VSOut i) : SV_Target {\n"
    "    float2 p = (i.uv - 0.5) * 2.0;\n"
    "    float r = length(p), px = 2.0 / 512.0;\n"
    "    float inside = saturate((1.0 - r) / px);\n"
    "    if (inside <= 0.0) return float4(0, 0, 0, 0);\n"
    "    float3 c = src.Sample(smp, i.uv).rgb;\n"
    "    c *= lerp(1.0, 0.35, smoothstep(0.80, 1.0, r));\n"
    "    float hair = (abs(p.x) < px * 1.2 && abs(p.y) > 0.10) || (abs(p.y) < px * 1.2 && abs(p.x) > 0.10) ? 1.0 : 0.0;\n"
    "    c = lerp(c, float3(0.02, 0.02, 0.02), hair * 0.85);\n"
    "    float dot_ = saturate((0.022 - r) / px);\n"
    "    c = lerp(c, float3(1.0, 0.08, 0.05), dot_);\n"
    "    float rim = saturate(1.0 - abs(r - 0.985) / (px * 2.5));\n"
    "    c = lerp(c, float3(0.0, 0.0, 0.0), rim);\n"
    "    return float4(c * inside, inside);\n"
    "}\n"
;

/* The lens drawn into an eye's own image (vr_draw_lens_eye): the disc at
 * four corners the runtime projected through that eye, so it is part of the
 * eye's picture and moves exactly as the gun drawn in it does. The pixel
 * shader is kLens's, or with lensUv.z set a square sight screen (a sci-fi
 * gun's, xbox_vr_set_scope_sight): a rounded square, a faint cyan cast and
 * lines across, a thin cyan frame, cross hairs as brackets round the middle
 * and the red dot. Vertex i of the two triangles: corners 0 1 2, 2 1 3;
 * corner k is at uv (k & 1, k >> 1). */
static const char kLensEye[] =
    "cbuffer LensEye : register(b7) { float4 corner[4]; float4 lensUv; };\n"
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VSOut vs_main(uint id : SV_VertexID) {\n"
    "    uint k = id < 3u ? id : (id == 3u ? 2u : (id == 4u ? 1u : 3u));\n"
    "    VSOut o;\n"
    "    o.pos = corner[k];\n"
    "    o.uv = float2(k & 1u, k >> 1u);\n"
    "    return o;\n"
    "}\n"
    "Texture2D<float4> src : register(t8);\n"
    "SamplerState smp : register(s8);\n"
    "float4 ps_main(VSOut i) : SV_Target {\n"
    "    float2 p = (i.uv - 0.5) * 2.0;\n"
    "    float r = length(p), px = 2.0 / 512.0;\n"
    /* The square screen: the signed distance to a square with rounded
     * corners (0 at its edge, negative inside). */
    "    if (lensUv.z > 0.5) {\n"
    "        float2 q = abs(p) - 0.84;\n"
    "        float sd = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - 0.14;\n"
    "        float ins = saturate(-sd / px);\n"
    "        if (ins <= 0.0) return float4(0, 0, 0, 0);\n"
    "        float3 s = src.Sample(smp, i.uv * lensUv.xy).rgb;\n"
    "        s = s * float3(0.88, 1.0, 1.0) + float3(0.0, 0.025, 0.035);\n"
    "        s *= 0.93 + 0.07 * step(0.5, frac(i.uv.y * 96.0));\n"
    "        s *= lerp(1.0, 0.6, smoothstep(-0.12, 0.0, sd));\n"
    "        float2 a = abs(p);\n"
    "        float brk = (a.x < px * 1.5 && a.y > 0.12 && a.y < 0.34) ||\n"
    "                    (a.y < px * 1.5 && a.x > 0.12 && a.x < 0.34) ||\n"
    "                    (abs(a.x - 0.34) < px * 1.5 && a.y > 0.26 && a.y < 0.34) ||\n"
    "                    (abs(a.y - 0.34) < px * 1.5 && a.x > 0.26 && a.x < 0.34) ? 1.0 : 0.0;\n"
    "        s = lerp(s, float3(0.35, 0.95, 1.0), brk * 0.9);\n"
    "        s = lerp(s, float3(1.0, 0.08, 0.05), saturate((0.026 - length(p)) / px));\n"
    "        float frame = saturate(1.0 - abs(sd + px * 3.0) / (px * 2.5));\n"
    "        s = lerp(s, float3(0.3, 0.85, 1.0), frame);\n"
    "        return float4(s * ins, ins);\n"
    "    }\n"
    "    float inside = saturate((1.0 - r) / px);\n"
    "    if (inside <= 0.0) return float4(0, 0, 0, 0);\n"
    "    float3 c = src.Sample(smp, i.uv * lensUv.xy).rgb;\n"
    "    c *= lerp(1.0, 0.35, smoothstep(0.80, 1.0, r));\n"
    "    float hair = (abs(p.x) < px * 1.2 && abs(p.y) > 0.10) || (abs(p.y) < px * 1.2 && abs(p.x) > 0.10) ? 1.0 : 0.0;\n"
    "    c = lerp(c, float3(0.02, 0.02, 0.02), hair * 0.85);\n"
    "    float dot_ = saturate((0.022 - r) / px);\n"
    "    c = lerp(c, float3(1.0, 0.08, 0.05), dot_);\n"
    "    float rim = saturate(1.0 - abs(r - 0.985) / (px * 2.5));\n"
    "    c = lerp(c, float3(0.0, 0.0, 0.0), rim);\n"
    "    return float4(c * inside, inside);\n"
    "}\n"
;

/* The laser sight's beam in an eye's image (vr_draw_beam_eye): a thin quad
 * whose corners the runtime projected (uv x across it, y along it from the
 * muzzle), one colour, soft at its edges and fading out along its length. */
static const char kBeamEye[] =
    "cbuffer BeamEye : register(b7) {\n"
    "    float4 corner[4]; float4 color; float4 shape;\n"
    "    float4 dinfo;\n"          /* scene pixels an image pixel (x, y), layer, on */
    "    float4 dmap;\n"           /* depth d = a + b / w: the world's (a, b), the gun's */
    "    float4 misc;\n"           /* units a metre, the world's bias, the gun's, gun pixels below */
    "    float4 misc2;\n"          /* a gun pixel nearer than this is not an occluder */
    "};\n"
    "Texture2DArray<float> sceneDepth : register(t9);\n"
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; float vz : TEXCOORD1; };\n"
    "VSOut vs_main(uint id : SV_VertexID) {\n"
    "    uint k = id < 3u ? id : (id == 3u ? 2u : (id == 4u ? 1u : 3u));\n"
    "    VSOut o;\n"
    "    o.pos = corner[k];\n"
    "    o.uv = float2(k & 1u, k >> 1u);\n"
    "    o.vz = corner[k].w;\n"
    "    return o;\n"
    "}\n"
    "float4 ps_main(VSOut i) : SV_Target {\n"
    /* Behind the scene: its depth there turned back into a distance in
     * front of the eye (d = a + b / w), through the gun's mapping for a
     * depth in the gun's slice, and set against the beam's own. */
    "    if (dinfo.w > 0.5) {\n"
    "        float d = sceneDepth.Load(int4(int2(i.pos.xy * dinfo.xy), (int)dinfo.z, 0));\n"
    "        bool gun = d < misc.w;\n"
    "        float2 m = gun ? dmap.zw : dmap.xy;\n"
    "        float den = d - m.x;\n"
    "        float ws = abs(den) > 1e-12 ? m.y / den : 1e30;\n"
    "        float bias = gun ? misc.z : misc.y;\n"
    "        if (ws > 0.0 && ws < i.vz * misc.x - bias && !(gun && ws < misc2.x)) discard;\n"
    "    }\n"
    /* A dot sight's dot (shape 2): a bright core, white at its heart, and a glow. */
    "    if (shape.x > 1.5) {\n"
    "        float r = length(i.uv * 2.0 - 1.0);\n"
    "        float core = 1.0 - smoothstep(0.16, 0.26, r);\n"
    "        float glow = 0.45 * pow(saturate(1.0 - r), 2.0);\n"
    "        float a = color.a * saturate(core + glow);\n"
    "        float3 rgb = lerp(color.rgb, float3(1.0, 0.85, 0.8), (1.0 - smoothstep(0.0, 0.12, r)) * 0.6);\n"
    "        return float4(rgb * a, a);\n"
    "    }\n"
    "    if (shape.x > 0.5) {\n"
    "        float r = length(i.uv * 2.0 - 1.0);\n"
    "        float inner = 1.0 - smoothstep(0.5, 0.62, r);\n"
    "        float da = color.a * (1.0 - smoothstep(0.88, 1.0, r));\n"
    "        return float4(color.rgb * inner * da, da);\n"
    "    }\n"
    "    float across = 1.0 - abs(i.uv.x - 0.5) * 2.0;\n"
    "    float a = color.a * saturate(across * 2.0) * pow(saturate(1.0 - i.uv.y), 1.5);\n"
    "    return float4(color.rgb * a, a);\n"
    "}\n"
;

/* The laser sight's beam in the scene's own pass (vr_draw_beam_scene): the
 * same beam as kBeamEye's, drawn at the title's present into both eyes at
 * once (multiview: each view its eye's corners; the scope's third view
 * none) and hidden by the depth test against the scene's depth while it is
 * still the pass's. Drawn after the pass had ended, onto each eye's image,
 * it read each eye's picture back in and wrote it out again, and kept the
 * scene's depth written out for its own test. Its strip is cut into
 * segments along it, each end's depth exact: the world's d = a + b / w at
 * the beam's distance less the bias an occluder must beat (title units),
 * which is not straight across the screen. */
#define BEAM_SEGMENTS 24u
static const char kBeamScene[] =
    "cbuffer BeamScene : register(b7) {\n"
    "    float4 corner[8];\n"      /* view 0's four corners, then view 1's (as kBeamEye's) */
    "    float4 color;\n"
    "    float4 zmap;\n"           /* the world's d = a + b / w (a, b), units a metre, bias; z 0: no test */
    "    float4 info;\n"           /* segments */
    "};\n"
    "#ifdef __spirv__\n"
    "#define VIEW_IN , uint vrView : SV_ViewID\n"
    "#define VIEW_OF vrView\n"
    "#else\n"
    "#define VIEW_IN\n"
    "#define VIEW_OF 0u\n"
    "#endif\n"
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VSOut vs_main(uint id : SV_VertexID VIEW_IN) {\n"
    "    uint seg = id / 6u, j = id - seg * 6u;\n"
    "    uint k = j < 3u ? j : (j == 3u ? 2u : (j == 4u ? 1u : 3u));\n"
    "    uint v = VIEW_OF;\n"
    "    VSOut o;\n"
    "    o.uv = float2(0, 0);\n"
    "    o.pos = float4(0, 0, 0, 1);\n"       /* the scope's view: every corner one point, nothing drawn */
    "    if (v > 1u) return o;\n"
    "    float side = (float)(k & 1u);\n"
    "    float t = ((float)seg + (float)(k >> 1u)) / info.x;\n"
    "    uint b = v * 4u;\n"
    "    float4 p = lerp(lerp(corner[b], corner[b + 2u], t), lerp(corner[b + 1u], corner[b + 3u], t), side);\n"
    "    float d = 0.0;\n"
    "    if (zmap.z > 0.0) {\n"
    "        float wt = p.w * zmap.z - zmap.w;\n"
    "        d = wt > 1e-6 ? saturate(zmap.x + zmap.y / wt) : 0.0;\n"
    "    }\n"
    "    p.z = d * p.w;\n"
    "    o.pos = p;\n"
    "    o.uv = float2(side, t);\n"
    "    return o;\n"
    "}\n"
    "float4 ps_main(VSOut i) : SV_Target {\n"
    "    float across = 1.0 - abs(i.uv.x - 0.5) * 2.0;\n"
    "    float a = color.a * saturate(across * 2.0) * pow(saturate(1.0 - i.uv.y), 1.5);\n"
    "    return float4(color.rgb * a, a);\n"
    "}\n"
;

/* SpaceWarp's motion vectors and depth (vr_draw_spacewarp): a full-screen
 * pass at the motion vectors' size, each pixel's scene depth turned back
 * into a distance and moved by the head since the last frame. */
static const char kSpaceWarp[] =
    "cbuffer SW : register(b7) {\n"
    "    float4 info;\n"          /* scene pixels a pixel (x, y), layer, y up */
    "    float4 dmap;\n"          /* the world's d = a + b / w (a, b), gun pixels below, units a metre */
    "    float4 tc; float4 tp;\n"  /* the eye's tangents now and before: l, r, u, d */
    "    float4 r0; float4 r1; float4 r2;\n"  /* view now -> view before, metres */
    "};\n"
    "Texture2DArray<float> sceneDepth : register(t9);\n"
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VSOut vs_main(uint id : SV_VertexID) {\n"
    "    float2 c = float2((id << 1) & 2, id & 2);\n"
    "    VSOut o;\n"
    "    o.pos = float4(c * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "    o.uv = c;\n"
    "    return o;\n"
    "}\n"
    "struct PSOut { float4 mv : SV_Target; float z : SV_Depth; };\n"
    "PSOut ps_main(VSOut i) {\n"
    "    PSOut o;\n"
    "    o.mv = float4(0, 0, 0, 0);\n"
    "    o.z = 1.0;\n"
    "    float d = sceneDepth.Load(int4(int2(i.pos.xy * info.xy), (int)info.z, 0));\n"
    "    if (d < dmap.z) return o;\n"            /* the gun's slice, the HUD: none, far */
    "    float2 ndc = float2(i.uv.x * 2.0 - 1.0, 1.0 - i.uv.y * 2.0);\n"
    "    float3 ray = float3((ndc.x * (tc.y - tc.x) + (tc.y + tc.x)) * 0.5,\n"
    "                        (ndc.y * (tc.z - tc.w) + (tc.z + tc.w)) * 0.5, -1.0);\n"
    "    float den = d - dmap.x;\n"
    "    float m = abs(den) < 1e-12 ? 1e30 : dmap.y / den / dmap.w;\n"
    /* The sky, the far plane, nothing drawn: fixed in the world at
     * infinity, so it moves with the head's turn alone. */
    "    bool inf = d >= 1.0 || m > 1e6;\n"
    "    if (!inf && !(m > 0.01)) return o;\n"
    "    float3 pv = ray * m;\n"
    "    float3 pp = inf ? float3(dot(r0.xyz, ray), dot(r1.xyz, ray), dot(r2.xyz, ray))\n"
    "                    : float3(dot(r0.xyz, pv) + r0.w, dot(r1.xyz, pv) + r1.w, dot(r2.xyz, pv) + r2.w);\n"
    "    float mp = -pp.z;\n"
    "    float zc = inf ? 1.0 : 1.0 - 0.05 / m;\n"
    "    o.z = saturate(zc);\n"
    "    if (mp < (inf ? 1e-3 : 0.01)) return o;\n"
    "    float2 q = float2((2.0 * pp.x / mp - (tp.y + tp.x)) / (tp.y - tp.x),\n"
    "                      (2.0 * pp.y / mp - (tp.z + tp.w)) / (tp.z - tp.w));\n"
    "    float2 v = ndc - q;\n"
    "    o.mv = float4(v.x, info.w > 0.5 ? v.y : -v.y, inf ? 0.0 : zc - (1.0 - 0.05 / mp), 0.0);\n"
    "    return o;\n"
    "}\n";

/* The comfort vignette: black over the image, none inside `inner` of the
 * eye's centre and all of `strength` from `outer`, the distances measured
 * in the image's height. Premultiplied, so dst * (1 - a). */
static const char kVignette[] =
    "cbuffer Vig : register(b7) { float4 v; float4 r; };\n"   /* centre, aspect, strength; inner, outer */
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VSOut vs_main(uint id : SV_VertexID) {\n"
    "    float2 c = float2((id << 1) & 2, id & 2);\n"
    "    VSOut o;\n"
    "    o.pos = float4(c * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "    o.uv = c;\n"
    "    return o;\n"
    "}\n"
    "float4 ps_main(VSOut i) : SV_Target {\n"
    "    float2 d = (i.uv - v.xy) * float2(v.z, 1.0);\n"
    "    float a = v.w * smoothstep(r.x, r.y, length(d));\n"
    "    return float4(0, 0, 0, a);\n"
    "}\n";

/* The scope's view copied out of a layer pixel for pixel (vr_draw_corner):
 * the top-left share lensUv.xy of `src` over the whole of the target's
 * viewport, opaque. A full-screen triangle as kHud's. */
static const char kCorner[] =
    "cbuffer LensEye : register(b7) { float4 corner[4]; float4 lensUv; };\n"
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VSOut vs_main(uint id : SV_VertexID) {\n"
    "    float2 c = float2((id << 1) & 2, id & 2);\n"
    "    VSOut o;\n"
    "    o.pos = float4(c * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "    o.uv = c;\n"
    "    return o;\n"
    "}\n"
    "Texture2D<float4> src : register(t8);\n"
    "SamplerState smp : register(s8);\n"
    "float4 ps_main(VSOut i) : SV_Target {\n"
    "    return float4(src.Sample(smp, i.uv * lensUv.xy).rgb, 1.0);\n"
    "}\n";

static struct {
    int            tried, failed;
    RhiShader     *hud_vs, *hud_ps, *lens_vs, *lens_ps, *lens_eye_vs, *lens_eye_ps;
    RhiShader     *corner_vs, *corner_ps;
    RhiShader     *beam_vs, *beam_ps, *vig_vs, *vig_ps, *sw_vs, *sw_ps;
    RhiShader     *beam_scene_vs, *beam_scene_ps;
    RhiDepthState *sw_depth;            /* SpaceWarp's: written, always */
    RhiDepthState *beam_ztest;          /* the beam in the scene's pass: tested, not written */
    RhiBlendState *premul;
    RhiBuffer     *cb;
    RhiImage      *font;
    RhiView       *font_srv;
    RhiSampler    *linear;
    RhiBlendState *opaque;
    RhiDepthState *depth;
    RhiRasterState *raster;
} g;

static RhiShader *compile(const char *srcs, size_t len, const char *name, uint32_t stage,
                          const char *entry, const char *target)
{
    RhiShaderSource src;
    RhiShader *s;
    char err[2048];

    memset(&src, 0, sizeof src);
    src.hlsl = srcs;
    src.len = len;
    src.name = name;
    src.entry = entry;
    src.target = target;
    err[0] = 0;
    s = rhi_shader_create(stage, &src, err, sizeof err);
    if (!s)
        fprintf(stderr, "[VR] the %s shader: %s\n", name, err[0] ? err : "failed");
    return s;
}

static int create(void)
{
    RhiBufferDesc bd;
    RhiBlendDesc bl;
    RhiDepthDesc ds;
    RhiRasterDesc rd;
    RhiImageDesc td;
    RhiSubresourceData init;
    RhiSamplerDesc sd;
    static uint8_t texels[94 * 8 * 8 * 4];
    const uint8_t *glyphs = d3d8_overlay_glyphs();
    int c, row, col;

    if (g.failed) return 0;
    if (g.tried) return g.cb != NULL;
    g.tried = 1;
    g.failed = 1;
    if (!rhi_device_ready())
        return 0;
    if (!(g.hud_vs = compile(kHud, sizeof kHud - 1, "vr hud", RHI_STAGE_VERTEX, "vs_main", "vs_4_0")) ||
        !(g.hud_ps = compile(kHud, sizeof kHud - 1, "vr hud", RHI_STAGE_PIXEL, "ps_main", "ps_4_0")) ||
        !(g.lens_vs = compile(kLens, sizeof kLens - 1, "vr lens", RHI_STAGE_VERTEX, "vs_main", "vs_4_0")) ||
        !(g.lens_ps = compile(kLens, sizeof kLens - 1, "vr lens", RHI_STAGE_PIXEL, "ps_main", "ps_4_0")))
        return 0;

    memset(&bd, 0, sizeof bd);
    bd.size = sizeof(WheelConstants);
    bd.usage = RHI_USAGE_DYNAMIC;
    bd.bind = RHI_BIND_UNIFORM;
    bd.cpu_access = RHI_CPU_WRITE;
    if (!(g.cb = rhi_buffer_create(&bd, NULL)))
        return 0;

    /* The font: 94 glyphs side by side, 8x8 each, white where set. */
    for (c = 0; c < 94; c++)
        for (row = 0; row < 8; row++)
            for (col = 0; col < 8; col++) {
                uint8_t on = (glyphs[c * 8 + row] >> col) & 1u ? 0xFF : 0x00;
                uint8_t *t = &texels[((size_t)row * 94 * 8 + (size_t)c * 8 + col) * 4];
                t[0] = t[1] = t[2] = t[3] = on;
            }
    memset(&td, 0, sizeof td);
    td.type = RHI_IMAGE_2D;
    td.width = 94 * 8;
    td.height = 8;
    td.depth = 1;
    td.mip_levels = 1;
    td.format = RHI_FORMAT_R8G8B8A8_UNORM;
    td.samples = 1;
    td.usage = RHI_USAGE_DEFAULT;
    td.bind = RHI_BIND_SAMPLED;
    init.data = texels;
    init.row_pitch = 94 * 8 * 4;
    init.slice_pitch = init.row_pitch * 8;
    if (!(g.font = rhi_image_create(&td, &init)) ||
        !(g.font_srv = rhi_view_create(g.font, RHI_VIEW_SAMPLED, NULL)))
        return 0;

    memset(&sd, 0, sizeof sd);
    sd.filter = RHI_FILTER_LINEAR;
    sd.address_u = sd.address_v = sd.address_w = RHI_ADDRESS_CLAMP;
    sd.max_lod = 1000.0f;
    if (!(g.linear = rhi_sampler_create(&sd)))
        return 0;

    memset(&bl, 0, sizeof bl);
    bl.enable = 0;
    bl.write_mask = RHI_WRITE_ALL;
    if (!(g.opaque = rhi_blend_state_create(&bl)))
        return 0;
    /* Premultiplied over what is there: the lens on an eye's picture. */
    bl.enable = 1;
    bl.src = bl.src_alpha = RHI_BLEND_ONE;
    bl.dst = bl.dst_alpha = RHI_BLEND_INV_SRC_ALPHA;
    bl.op = bl.op_alpha = RHI_BLEND_OP_ADD;
    g.premul = rhi_blend_state_create(&bl);
    g.lens_eye_vs = compile(kLensEye, sizeof kLensEye - 1, "vr lens eye", RHI_STAGE_VERTEX,
                            "vs_main", "vs_4_0");
    g.lens_eye_ps = compile(kLensEye, sizeof kLensEye - 1, "vr lens eye", RHI_STAGE_PIXEL,
                            "ps_main", "ps_4_0");
    g.corner_vs = compile(kCorner, sizeof kCorner - 1, "vr lens copy", RHI_STAGE_VERTEX,
                          "vs_main", "vs_4_0");
    g.corner_ps = compile(kCorner, sizeof kCorner - 1, "vr lens copy", RHI_STAGE_PIXEL,
                          "ps_main", "ps_4_0");
    g.beam_vs = compile(kBeamEye, sizeof kBeamEye - 1, "vr beam eye", RHI_STAGE_VERTEX,
                        "vs_main", "vs_4_0");
    g.beam_ps = compile(kBeamEye, sizeof kBeamEye - 1, "vr beam eye", RHI_STAGE_PIXEL,
                        "ps_main", "ps_4_0");
    g.vig_vs = compile(kVignette, sizeof kVignette - 1, "vr vignette", RHI_STAGE_VERTEX,
                       "vs_main", "vs_4_0");
    g.vig_ps = compile(kVignette, sizeof kVignette - 1, "vr vignette", RHI_STAGE_PIXEL,
                       "ps_main", "ps_4_0");
    g.sw_vs = compile(kSpaceWarp, sizeof kSpaceWarp - 1, "vr spacewarp", RHI_STAGE_VERTEX,
                      "vs_main", "vs_4_0");
    g.sw_ps = compile(kSpaceWarp, sizeof kSpaceWarp - 1, "vr spacewarp", RHI_STAGE_PIXEL,
                      "ps_main", "ps_4_0");
    memset(&ds, 0, sizeof ds);
    ds.depth_enable = 1;
    ds.depth_write = 1;
    ds.depth_func = RHI_CMP_ALWAYS;
    g.sw_depth = rhi_depth_state_create(&ds);
    ds.depth_write = 0;
    ds.depth_func = RHI_CMP_LESS_EQUAL;
    g.beam_ztest = rhi_depth_state_create(&ds);
    g.beam_scene_vs = compile(kBeamScene, sizeof kBeamScene - 1, "vr beam scene", RHI_STAGE_VERTEX,
                              "vs_main", "vs_4_0");
    g.beam_scene_ps = compile(kBeamScene, sizeof kBeamScene - 1, "vr beam scene", RHI_STAGE_PIXEL,
                              "ps_main", "ps_4_0");
    memset(&ds, 0, sizeof ds);
    if (!(g.depth = rhi_depth_state_create(&ds)))
        return 0;
    memset(&rd, 0, sizeof rd);
    rd.fill = RHI_FILL_SOLID;
    rd.cull = RHI_CULL_NONE;
    rd.depth_clip = 1;
    if (!(g.raster = rhi_raster_state_create(&rd)))
        return 0;
    g.failed = 0;
    return 1;
}

static void full_screen(RhiView *dst, unsigned w, unsigned h, RhiShader *vs, RhiShader *ps)
{
    RhiViewport vp;
    float bf[4] = { 1, 1, 1, 1 };

    vp.x = vp.y = 0.0f;
    vp.width = (float)w;
    vp.height = (float)h;
    vp.min_depth = 0.0f;
    vp.max_depth = 1.0f;
    rhi_set_render_target(dst, NULL);
    rhi_set_viewports(1, &vp);
    rhi_set_vertex_layout(NULL);
    rhi_set_topology(RHI_TOPOLOGY_TRIANGLES);
    rhi_set_shader(RHI_STAGE_VERTEX, vs);
    rhi_set_shader(RHI_STAGE_PIXEL, ps);
    rhi_set_blend_state(g.opaque, bf, 0xFFFFFFFF);
    rhi_set_depth_state(g.depth, 0);
    rhi_set_raster_state(g.raster);
    rhi_draw(3, 0);
}

void vr_draw_hud(RhiView *src, RhiView *dst, unsigned w, unsigned h)
{
    RhiOutputState saved;

    if (!src || !dst || !create())
        return;
    rhi_output_save(&saved);
    rhi_set_textures(8, 1, &src);
    rhi_set_samplers(8, 1, &g.linear);
    full_screen(dst, w, h, g.hud_vs, g.hud_ps);
    rhi_output_restore(&saved);
}

void vr_draw_lens(RhiView *src, RhiView *dst, unsigned size)
{
    RhiOutputState saved;

    if (!src || !dst || !create())
        return;
    rhi_output_save(&saved);
    rhi_set_textures(8, 1, &src);
    rhi_set_samplers(8, 1, &g.linear);
    full_screen(dst, size, size, g.lens_vs, g.lens_ps);
    rhi_output_restore(&saved);
}

void vr_draw_lens_eye(RhiView *src, RhiView *dst, unsigned w, unsigned h, const float corner[16],
                      float uv_x, float uv_y, int square)
{
    RhiOutputState saved;
    RhiViewport vp;
    float bf[4] = { 1, 1, 1, 1 };
    void *mapped;

    if (!src || !dst || !corner || !create() || !g.lens_eye_vs || !g.lens_eye_ps || !g.premul)
        return;
    if ((mapped = rhi_buffer_map(g.cb, RHI_MAP_WRITE_DISCARD)) != NULL) {
        float uv[4];
        uv[0] = uv_x > 0.0f ? uv_x : 1.0f;
        uv[1] = uv_y > 0.0f ? uv_y : 1.0f;
        uv[2] = square ? 1.0f : 0.0f;
        uv[3] = 0.0f;
        memset(mapped, 0, sizeof(WheelConstants));
        memcpy(mapped, corner, 16 * sizeof(float));
        memcpy((char *)mapped + 16 * sizeof(float), uv, sizeof uv);
        rhi_buffer_unmap(g.cb);
    }
    rhi_output_save(&saved);
    vp.x = vp.y = 0.0f;
    vp.width = (float)w;
    vp.height = (float)h;
    vp.min_depth = 0.0f;
    vp.max_depth = 1.0f;
    rhi_set_render_target(dst, NULL);
    rhi_set_viewports(1, &vp);
    rhi_set_vertex_layout(NULL);
    rhi_set_topology(RHI_TOPOLOGY_TRIANGLES);
    rhi_set_shader(RHI_STAGE_VERTEX, g.lens_eye_vs);
    rhi_set_shader(RHI_STAGE_PIXEL, g.lens_eye_ps);
    rhi_set_uniform_buffers(RHI_STAGE_VERTEX, 7, 1, &g.cb);
    rhi_set_uniform_buffers(RHI_STAGE_PIXEL, 7, 1, &g.cb);
    rhi_set_textures(8, 1, &src);
    rhi_set_samplers(8, 1, &g.linear);
    rhi_set_blend_state(g.premul, bf, 0xFFFFFFFF);
    rhi_set_depth_state(g.depth, 0);
    rhi_set_raster_state(g.raster);
    rhi_draw(6, 0);
    {
        RhiView *none = NULL;
        rhi_set_textures(8, 1, &none);
    }
    rhi_output_restore(&saved);
}

int vr_draw_corner(RhiView *src, RhiView *dst, unsigned w, unsigned h, float uv_x, float uv_y)
{
    RhiOutputState saved;
    void *mapped;

    if (!src || !dst || !w || !h || !create() || !g.corner_vs || !g.corner_ps)
        return 0;
    if ((mapped = rhi_buffer_map(g.cb, RHI_MAP_WRITE_DISCARD)) != NULL) {
        float uv[4];
        uv[0] = uv_x;
        uv[1] = uv_y;
        uv[2] = uv[3] = 0.0f;
        memset(mapped, 0, sizeof(WheelConstants));
        memcpy((char *)mapped + 16 * sizeof(float), uv, sizeof uv);
        rhi_buffer_unmap(g.cb);
    }
    rhi_output_save(&saved);
    rhi_set_uniform_buffers(RHI_STAGE_PIXEL, 7, 1, &g.cb);
    rhi_set_textures(8, 1, &src);
    rhi_set_samplers(8, 1, &g.linear);
    full_screen(dst, w, h, g.corner_vs, g.corner_ps);
    {
        RhiView *none = NULL;
        rhi_set_textures(8, 1, &none);
    }
    rhi_output_restore(&saved);
    return 1;
}

static void beam_draw(RhiView *dst, unsigned w, unsigned h, const float corner[16],
                      const float rgba[4], float shape, const VrBeamDepth *bd)
{
    RhiOutputState saved;
    RhiViewport vp;
    float bf[4] = { 1, 1, 1, 1 };
    void *mapped;

    if (!dst || !corner || !rgba || !create() || !g.beam_vs || !g.beam_ps || !g.premul)
        return;
    if ((mapped = rhi_buffer_map(g.cb, RHI_MAP_WRITE_DISCARD)) != NULL) {
        memset(mapped, 0, sizeof(WheelConstants));
        memcpy(mapped, corner, 16 * sizeof(float));
        memcpy((char *)mapped + 16 * sizeof(float), rgba, 4 * sizeof(float));
        memcpy((char *)mapped + 20 * sizeof(float), &shape, sizeof(float));
        if (bd && bd->depth) {
            float *f = (float *)mapped;
            f[24] = bd->scale_x;
            f[25] = bd->scale_y;
            f[26] = (float)bd->layer;
            f[27] = 1.0f;
            f[28] = bd->world_ab[0];
            f[29] = bd->world_ab[1];
            f[30] = bd->gun_ab[0];
            f[31] = bd->gun_ab[1];
            f[32] = bd->units_a_metre;
            f[33] = bd->bias_world;
            f[34] = bd->bias_gun;
            f[35] = bd->gun_below;
            f[36] = bd->gun_floor;
        }
        rhi_buffer_unmap(g.cb);
    }
    rhi_output_save(&saved);
    vp.x = vp.y = 0.0f;
    vp.width = (float)w;
    vp.height = (float)h;
    vp.min_depth = 0.0f;
    vp.max_depth = 1.0f;
    rhi_set_render_target(dst, NULL);
    rhi_set_viewports(1, &vp);
    rhi_set_vertex_layout(NULL);
    rhi_set_topology(RHI_TOPOLOGY_TRIANGLES);
    rhi_set_shader(RHI_STAGE_VERTEX, g.beam_vs);
    rhi_set_shader(RHI_STAGE_PIXEL, g.beam_ps);
    rhi_set_uniform_buffers(RHI_STAGE_VERTEX, 7, 1, &g.cb);
    rhi_set_uniform_buffers(RHI_STAGE_PIXEL, 7, 1, &g.cb);
    if (bd && bd->depth)
        rhi_set_textures(9, 1, &bd->depth);
    rhi_set_blend_state(g.premul, bf, 0xFFFFFFFF);
    rhi_set_depth_state(g.depth, 0);
    rhi_set_raster_state(g.raster);
    rhi_draw(6, 0);
    if (bd && bd->depth) {
        RhiView *none = NULL;
        rhi_set_textures(9, 1, &none);
    }
    rhi_output_restore(&saved);
}

void vr_draw_spacewarp(RhiView *mv, RhiView *depth, unsigned w, unsigned h, const VrSpaceWarpEye *e)
{
    RhiOutputState saved;
    RhiViewport vp;
    float bf[4] = { 1, 1, 1, 1 };
    void *mapped;

    if (!mv || !depth || !e || !e->bd.depth || !w || !h || !create() || !g.sw_vs || !g.sw_ps ||
        !g.sw_depth || !g.opaque)
        return;
    if ((mapped = rhi_buffer_map(g.cb, RHI_MAP_WRITE_DISCARD)) != NULL) {
        float *f = (float *)mapped;
        int k;
        memset(mapped, 0, sizeof(WheelConstants));
        f[0] = e->bd.scale_x;
        f[1] = e->bd.scale_y;
        f[2] = (float)e->bd.layer;
        f[3] = e->flip_y ? 1.0f : 0.0f;
        f[4] = e->bd.world_ab[0];
        f[5] = e->bd.world_ab[1];
        f[6] = e->bd.gun_below;
        f[7] = e->bd.units_a_metre > 0.0f ? e->bd.units_a_metre : 1.0f;
        for (k = 0; k < 4; k++) {
            f[8 + k] = e->tan_cur[k];
            f[12 + k] = e->tan_prev[k];
        }
        for (k = 0; k < 12; k++)
            f[16 + k] = e->r[k];
        rhi_buffer_unmap(g.cb);
    }
    rhi_output_save(&saved);
    vp.x = vp.y = 0.0f;
    vp.width = (float)w;
    vp.height = (float)h;
    vp.min_depth = 0.0f;
    vp.max_depth = 1.0f;
    rhi_set_render_target(mv, depth);
    rhi_set_viewports(1, &vp);
    rhi_set_vertex_layout(NULL);
    rhi_set_topology(RHI_TOPOLOGY_TRIANGLES);
    rhi_set_shader(RHI_STAGE_VERTEX, g.sw_vs);
    rhi_set_shader(RHI_STAGE_PIXEL, g.sw_ps);
    rhi_set_uniform_buffers(RHI_STAGE_PIXEL, 7, 1, &g.cb);
    rhi_set_textures(9, 1, &e->bd.depth);
    rhi_set_blend_state(g.opaque, bf, 0xFFFFFFFF);
    rhi_set_depth_state(g.sw_depth, 0);
    rhi_set_raster_state(g.raster);
    rhi_draw(3, 0);
    {
        RhiView *none = NULL;
        rhi_set_textures(9, 1, &none);
    }
    rhi_output_restore(&saved);
}

void vr_draw_beam_eye(RhiView *dst, unsigned w, unsigned h, const float corner[16],
                      const float rgba[4], const VrBeamDepth *depth)
{
    beam_draw(dst, w, h, corner, rgba, 0.0f, depth);
}

int vr_draw_beam_scene(RhiView *rtv, RhiView *dsv, unsigned w, unsigned h, const float corner[32],
                       const float rgba[4], const VrBeamDepth *bd)
{
    RhiOutputState saved;
    RhiViewport vp;
    float bf[4] = { 1, 1, 1, 1 };
    void *mapped;

    if (!rtv || !dsv || !w || !h || !corner || !rgba || !create() || !g.beam_scene_vs ||
        !g.beam_scene_ps || !g.beam_ztest || !g.premul)
        return 0;
    if (!(mapped = rhi_buffer_map(g.cb, RHI_MAP_WRITE_DISCARD)))
        return 0;
    {
        float *f = (float *)mapped;
        memset(mapped, 0, sizeof(WheelConstants));
        memcpy(f, corner, 32 * sizeof(float));
        memcpy(f + 32, rgba, 4 * sizeof(float));
        if (bd && bd->units_a_metre > 0.0f) {
            f[36] = bd->world_ab[0];
            f[37] = bd->world_ab[1];
            f[38] = bd->units_a_metre;
            f[39] = bd->bias_world;
        }
        f[40] = (float)BEAM_SEGMENTS;
        rhi_buffer_unmap(g.cb);
    }
    rhi_output_save(&saved);
    /* The scene's own targets, as its draws bind them: the pass they are
     * in goes on (a change of either would end it). Its viewport: the part
     * drawn into (dynamic resolution), from the top left, as the title's. */
    vp.x = vp.y = 0.0f;
    vp.width = (float)w;
    vp.height = (float)h;
    vp.min_depth = 0.0f;
    vp.max_depth = 1.0f;
    rhi_set_render_target(rtv, dsv);
    rhi_set_viewports(1, &vp);
    rhi_set_vertex_layout(NULL);
    rhi_set_topology(RHI_TOPOLOGY_TRIANGLES);
    rhi_set_shader(RHI_STAGE_VERTEX, g.beam_scene_vs);
    rhi_set_shader(RHI_STAGE_PIXEL, g.beam_scene_ps);
    rhi_set_uniform_buffers(RHI_STAGE_VERTEX, 7, 1, &g.cb);
    rhi_set_uniform_buffers(RHI_STAGE_PIXEL, 7, 1, &g.cb);
    rhi_set_blend_state(g.premul, bf, 0xFFFFFFFF);
    rhi_set_depth_state(g.beam_ztest, 0);
    rhi_set_raster_state(g.raster);
    rhi_draw(6u * BEAM_SEGMENTS, 0);
    rhi_output_restore(&saved);
    return 1;
}

void vr_draw_vignette(RhiView *dst, unsigned w, unsigned h, const float centre[2],
                      float strength, float inner, float outer)
{
    RhiOutputState saved;
    float bf[4] = { 1, 1, 1, 1 };
    void *mapped;

    if (!dst || !w || !h || strength <= 0.0f || !create() || !g.vig_vs || !g.vig_ps || !g.premul)
        return;
    if ((mapped = rhi_buffer_map(g.cb, RHI_MAP_WRITE_DISCARD)) != NULL) {
        float *f = (float *)mapped;
        memset(mapped, 0, sizeof(WheelConstants));
        f[0] = centre[0];
        f[1] = centre[1];
        f[2] = (float)w / (float)h;
        f[3] = strength > 1.0f ? 1.0f : strength;
        f[4] = inner;
        f[5] = outer;
        rhi_buffer_unmap(g.cb);
    }
    rhi_output_save(&saved);
    rhi_set_uniform_buffers(RHI_STAGE_PIXEL, 7, 1, &g.cb);
    {
        RhiViewport vp;
        vp.x = vp.y = 0.0f;
        vp.width = (float)w;
        vp.height = (float)h;
        vp.min_depth = 0.0f;
        vp.max_depth = 1.0f;
        rhi_set_render_target(dst, NULL);
        rhi_set_viewports(1, &vp);
    }
    rhi_set_vertex_layout(NULL);
    rhi_set_topology(RHI_TOPOLOGY_TRIANGLES);
    rhi_set_shader(RHI_STAGE_VERTEX, g.vig_vs);
    rhi_set_shader(RHI_STAGE_PIXEL, g.vig_ps);
    rhi_set_blend_state(g.premul, bf, 0xFFFFFFFF);
    rhi_set_depth_state(g.depth, 0);
    rhi_set_raster_state(g.raster);
    rhi_draw(3, 0);
    rhi_output_restore(&saved);
}

void vr_draw_dot(RhiView *dst, unsigned w, unsigned h, const float corner[16],
                 const float rgba[4])
{
    beam_draw(dst, w, h, corner, rgba, 1.0f, NULL);
}

void vr_draw_sight_dot(RhiView *dst, unsigned w, unsigned h, const float corner[16],
                       const float rgba[4])
{
    beam_draw(dst, w, h, corner, rgba, 2.0f, NULL);
}

/* ── the weapon select: the hand wheel ────────────────────────────────── */

static void vr_draw_ring(RhiView *dst, unsigned size, const VrWheelView *wv);

void vr_draw_wheel(RhiView *dst, unsigned size, const VrWheelView *wv)
{
    vr_draw_ring(dst, size, wv);
}

/* ── the VR menu ──────────────────────────────────────────────────────────
 *
 * The "Glass" look: a dark rounded panel, a rail of pages down its left
 * (the current one filled cyan, RESUME at its foot), and the page's rows in
 * cards under small headings, each with its own control: a switch, options
 * side by side (or the value between arrows when they do not fit), a
 * slider with its value, buttons side by side. The highlighted row is
 * washed and ringed in cyan; a page longer than the panel scrolls to keep it
 * in view. Laid out on a 720-unit square (the design's) scaled to the image.
 *
 * It is drawn as a list of quads in one cbuffer (MenuConstants): rounded
 * rectangles with an edge (signed distance, so any size stays smooth),
 * capsules (the arrows) and glyphs from the system font's atlas
 * (vr_rt_font_atlas), each face rasterised at the pixel size it is drawn at.
 * Three layers: the panel and rail; the rows, scissored to the content
 * area; then what sits over them (the fades at a scrolled edge, the title,
 * the hints). */

#define MQ_MAX 1000                     /* quads a draw (a cbuffer is 64 KB) */
#define MQ_ALL 2400                     /* quads a layer */

typedef struct { float rect[4], fill[4], aux[4], shape[4]; } MenuQuad;
typedef struct { float info[4]; MenuQuad q[MQ_MAX]; } MenuConstants;

static const char kMenu[] =
    "cbuffer Menu : register(b7) { float4 info; float4 q[4000]; };\n"
    "struct VSOut {\n"
    "    float4 pos : SV_Position; float2 p : TEXCOORD0; float2 uv : TEXCOORD1;\n"
    "    nointerpolation float4 rect : TEXCOORD2; nointerpolation float4 fill : TEXCOORD3;\n"
    "    nointerpolation float4 aux : TEXCOORD4; nointerpolation float4 shape : TEXCOORD5;\n"
    "};\n"
    /* Quad k is vertices 6k..6k+5. rect: a box's corners (pixels), or a
     * capsule's two ends, or a ring wedge's middle and its inner and outer
     * radii; fill: its colour; aux: the edge's colour, or a glyph's cell in
     * the atlas, or a wedge's middle angle (clockwise from up) and half its
     * span, radians; shape: radius, edge width, kind (0 box, 1 glyph,
     * 2 capsule, 3 wedge), softness (pixels). */
    "VSOut vs_main(uint id : SV_VertexID) {\n"
    "    uint k = id / 6u, v = id - k * 6u;\n"
    "    uint c = v < 3u ? v : (v == 3u ? 2u : (v == 4u ? 1u : 3u));\n"
    "    float2 t = float2(c & 1u, c >> 1u);\n"
    "    float4 r = q[k * 4u], s = q[k * 4u + 3u];\n"
    "    float2 lo = r.xy, hi = r.zw;\n"
    "    if (s.z > 1.5) { lo = min(r.xy, r.zw) - s.x; hi = max(r.xy, r.zw) + s.x; }\n"
    "    if (s.z > 2.5) { lo = r.xy - r.w; hi = r.xy + r.w; }\n"
    "    float grow = s.z > 0.5 && s.z < 1.5 ? 0.0 : max(s.w, 1.0) + 1.0;\n"
    "    float2 p = lerp(lo - grow, hi + grow, t);\n"
    "    VSOut o;\n"
    "    o.pos = float4(p / info.zw * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "    o.p = p;\n"
    "    o.uv = lerp(q[k * 4u + 2u].xy, q[k * 4u + 2u].zw, t) / info.xy;\n"
    "    o.rect = r; o.fill = q[k * 4u + 1u]; o.aux = q[k * 4u + 2u]; o.shape = s;\n"
    "    return o;\n"
    "}\n"
    "Texture2D<float4> atlas : register(t8);\n"
    "SamplerState smp : register(s8);\n"
    "float4 ps_main(VSOut i) : SV_Target {\n"
    "    float4 col = i.fill;\n"
    "    float sd;\n"
    "    if (i.shape.z > 0.5 && i.shape.z < 1.5) {\n"
    "        float a = atlas.Sample(smp, i.uv).r * col.a;\n"
    "        return float4(col.rgb * a, a);\n"
    "    }\n"
    "    if (i.shape.z > 2.5) {\n"
    "        float2 v = i.p - i.rect.xy;\n"
    "        float d = length(v);\n"
    "        float band = abs(d - (i.rect.z + i.rect.w) * 0.5) - (i.rect.w - i.rect.z) * 0.5;\n"
    "        float da = abs(fmod(atan2(v.x, -v.y) - i.aux.x + 9.42477796, 6.28318531) - 3.14159265);\n"
    "        sd = max(band, (da - i.aux.y) * d);\n"
    "    } else if (i.shape.z > 1.5) {\n"
    "        float2 pa = i.p - i.rect.xy, ba = i.rect.zw - i.rect.xy;\n"
    "        float h = saturate(dot(pa, ba) / max(dot(ba, ba), 1e-6));\n"
    "        sd = length(pa - ba * h) - i.shape.x;\n"
    "    } else {\n"
    "        float2 c = (i.rect.xy + i.rect.zw) * 0.5, hs = (i.rect.zw - i.rect.xy) * 0.5;\n"
    "        float2 d = abs(i.p - c) - hs + i.shape.x;\n"
    "        sd = length(max(d, 0.0)) + min(max(d.x, d.y), 0.0) - i.shape.x;\n"
    "        if (i.shape.y > 0.0) col = lerp(i.aux, col, saturate(0.5 - (sd + i.shape.y)));\n"
    "    }\n"
    "    float a = col.a * saturate(0.5 - sd / max(i.shape.w, 1.0));\n"
    "    return float4(col.rgb * a, a);\n"
    "}\n";

/* The faces the menu uses: their size in design units and weight. */
enum { F_LABEL, F_OPT, F_VALUE, F_SUB, F_HINT, F_HINT_B, F_SECTION, F_RAILHEAD, F_RAIL, F_TITLE,
       F_BODY, F_ABOUT, F_COUNT };      /* BODY, ABOUT: the wide panel's right-hand column */
static const struct { float size; int bold; } k_faces[F_COUNT] = {
    { 16, 0 }, { 13, 0 }, { 14, 0 }, { 13, 0 }, { 12, 0 }, { 12, 1 }, { 12, 1 }, { 13, 1 },
    { 15, 0 }, { 30, 1 }, { 15, 0 }, { 22, 1 },
};

static struct {
    int          tried, ok;
    unsigned     size;                  /* the image the atlas was made for */
    RhiShader   *vs, *ps;
    RhiBuffer   *cb;
    RhiRasterState *clip;
    RhiImage    *img;
    RhiView     *srv;
    VrFontAtlas  font;
    int          face_of[F_COUNT];      /* the atlas's face for each */
    float        scale_of[F_COUNT];     /* its glyphs' size, of their texels */
    float        s;                     /* pixels a design unit */
    MenuQuad     q[4][MQ_ALL];          /* 3: the rail's tabs, clipped to the rail */
    int          nq[4];
    float        scroll, scroll_to;
    int          scroll_page;
    int          manual, manual_sel;    /* the scroll bar put the rows there, the highlight then */
    float        rscroll, rscroll_to;   /* the rail of pages, when it scrolls */
    int          rmanual, rmanual_tab;  /* its scroll bar put it there, on that page */
} M;

/* The overlay's 8x8 font as an atlas, where the platform makes none. */
static int font_fallback(VrFontAtlas *a)
{
    const uint8_t *glyphs = d3d8_overlay_glyphs();
    int c, row, col;

    memset(a, 0, sizeof *a);
    a->w = 95 * 8;
    a->h = 8;
    if (!(a->alpha = (uint8_t *)calloc((size_t)a->w * a->h, 1)))
        return 0;
    for (c = 0; c < 94; c++)
        for (row = 0; row < 8; row++)
            for (col = 0; col < 8; col++)
                if ((glyphs[c * 8 + row] >> col) & 1u)
                    a->alpha[(size_t)row * a->w + (size_t)(c + 1) * 8 + col] = 0xFF;
    a->nfaces = 1;
    for (c = 0; c < 95; c++) {
        VrGlyph *gl = &a->face[0].g[c];
        gl->x = (int16_t)(c * 8);
        gl->w = gl->h = c ? 8 : 0;
        gl->top = -7;
        gl->adv64 = 7 * 64;
    }
    a->face[0].ascent = 7;
    a->face[0].descent = 1;
    return 1;
}

int vr_font_atlas_parse(VrFontAtlas *out, const uint8_t *buf, size_t len, int n)
{
    const int32_t *v = (const int32_t *)(const void *)buf;
    size_t ints, need;
    int f, gi, faces, glyphs;

    memset(out, 0, sizeof *out);
    if (len < 20 || v[0] != 0x41465256)
        return 0;
    faces = v[3];
    glyphs = v[4];
    if (faces != n || faces > VR_FONT_FACES || glyphs != VR_FONT_GLYPHS || v[1] <= 0 || v[2] <= 0)
        return 0;
    ints = 5 + (size_t)faces * (2 + (size_t)glyphs * 7);
    need = ints * 4 + (size_t)v[1] * (size_t)v[2];
    if (len < need)
        return 0;
    out->w = v[1];
    out->h = v[2];
    out->nfaces = faces;
    v += 5;
    for (f = 0; f < faces; f++) {
        out->face[f].ascent = *v++;
        out->face[f].descent = *v++;
        for (gi = 0; gi < glyphs; gi++, v += 7) {
            VrGlyph *q = &out->face[f].g[gi];
            q->x = (int16_t)v[0]; q->y = (int16_t)v[1]; q->w = (int16_t)v[2]; q->h = (int16_t)v[3];
            q->left = (int16_t)v[4]; q->top = (int16_t)v[5]; q->adv64 = v[6];
        }
    }
    if (!(out->alpha = (uint8_t *)malloc((size_t)out->w * out->h)))
        return 0;
    memcpy(out->alpha, buf + ints * 4, (size_t)out->w * out->h);
    return 1;
}

static int menu_create(unsigned size)
{
    RhiBufferDesc bd;
    RhiRasterDesc rd;
    RhiImageDesc td;
    RhiSubresourceData init;
    int px[F_COUNT], bold[F_COUNT], f, real;

    if (M.ok && M.size == size)
        return 1;
    if (M.tried && !M.ok)
        return 0;
    if (!create())
        return 0;
    if (!M.tried) {
        M.tried = 1;
        if (!(M.vs = compile(kMenu, sizeof kMenu - 1, "vr menu", RHI_STAGE_VERTEX, "vs_main", "vs_4_0")) ||
            !(M.ps = compile(kMenu, sizeof kMenu - 1, "vr menu", RHI_STAGE_PIXEL, "ps_main", "ps_4_0")))
            return 0;
        memset(&bd, 0, sizeof bd);
        bd.size = sizeof(MenuConstants);
        bd.usage = RHI_USAGE_DYNAMIC;
        bd.bind = RHI_BIND_UNIFORM;
        bd.cpu_access = RHI_CPU_WRITE;
        if (!(M.cb = rhi_buffer_create(&bd, NULL)))
            return 0;
        memset(&rd, 0, sizeof rd);
        rd.fill = RHI_FILL_SOLID;
        rd.cull = RHI_CULL_NONE;
        rd.depth_clip = 1;
        rd.scissor = 1;
        if (!(M.clip = rhi_raster_state_create(&rd)))
            return 0;
    }
    /* The faces, at this image's size. */
    M.ok = 0;
    if (M.srv) { rhi_view_destroy(M.srv); M.srv = NULL; }
    if (M.img) { rhi_image_destroy(M.img); M.img = NULL; }
    free(M.font.alpha);
    memset(&M.font, 0, sizeof M.font);
    M.s = (float)size / 720.0f;
    for (f = 0; f < F_COUNT; f++) {
        px[f] = (int)(k_faces[f].size * M.s + 0.5f);
        bold[f] = k_faces[f].bold;
    }
    real = vr_rt_font_atlas(&M.font, px, bold, F_COUNT);
    if (!real && !font_fallback(&M.font))
        return 0;
    for (f = 0; f < F_COUNT; f++) {
        M.face_of[f] = real ? f : 0;
        M.scale_of[f] = real ? 1.0f : (float)px[f] / 9.0f;
    }
    memset(&td, 0, sizeof td);
    td.type = RHI_IMAGE_2D;
    td.width = (uint32_t)M.font.w;
    td.height = (uint32_t)M.font.h;
    td.depth = 1;
    td.mip_levels = 1;
    td.format = RHI_FORMAT_R8_UNORM;
    td.samples = 1;
    td.usage = RHI_USAGE_DEFAULT;
    td.bind = RHI_BIND_SAMPLED;
    init.data = M.font.alpha;
    init.row_pitch = (uint32_t)M.font.w;
    init.slice_pitch = init.row_pitch * (uint32_t)M.font.h;
    if (!(M.img = rhi_image_create(&td, &init)) ||
        !(M.srv = rhi_view_create(M.img, RHI_VIEW_SAMPLED, NULL)))
        return 0;
    fprintf(stderr, "[VR] menu: %s font, %dx%d atlas, %u px image\n", real ? "the system's" : "the 8x8",
            M.font.w, M.font.h, size);
    M.size = size;
    M.ok = 1;
    return 1;
}

/* ── the menu's quads (design units in, pixels out) ── */

static MenuQuad *quad(int layer)
{
    if (M.nq[layer] >= MQ_ALL)
        return NULL;
    return memset(&M.q[layer][M.nq[layer]++], 0, sizeof(MenuQuad));
}

/* A box: corner radius r, filled, its edge `bw` wide in `edge` (or none),
 * soft over `soft` pixels (1: just smooth). */
static MenuQuad *box(int layer, float x0, float y0, float x1, float y1, float r, uint32_t fill,
                     float fa, uint32_t edge, float ea, float bw, float soft)
{
    MenuQuad *q = quad(layer);
    float s = M.s, hw = (x1 - x0) * 0.5f, hh = (y1 - y0) * 0.5f;

    if (!q)
        return NULL;
    if (r > hw) r = hw;
    if (r > hh) r = hh;
    if (r < 0.0f) r = 0.0f;
    q->rect[0] = x0 * s; q->rect[1] = y0 * s; q->rect[2] = x1 * s; q->rect[3] = y1 * s;
    q->fill[0] = (float)((fill >> 16) & 0xFF) / 255.0f;
    q->fill[1] = (float)((fill >> 8) & 0xFF) / 255.0f;
    q->fill[2] = (float)(fill & 0xFF) / 255.0f;
    q->fill[3] = fa;
    q->aux[0] = (float)((edge >> 16) & 0xFF) / 255.0f;
    q->aux[1] = (float)((edge >> 8) & 0xFF) / 255.0f;
    q->aux[2] = (float)(edge & 0xFF) / 255.0f;
    q->aux[3] = ea;
    q->shape[0] = r * s;
    q->shape[1] = bw * s;
    q->shape[2] = 0.0f;
    q->shape[3] = soft;
    return q;
}

/* a to b by t (0..1), each channel. */
static uint32_t mix_rgb(uint32_t a, uint32_t b, float t)
{
    uint32_t out = 0;
    int sh;

    for (sh = 0; sh <= 16; sh += 8) {
        float ca = (float)((a >> sh) & 0xFF), cb = (float)((b >> sh) & 0xFF);
        out |= (uint32_t)(ca + (cb - ca) * t + 0.5f) << sh;
    }
    return out;
}

static void fill_box(int layer, float x0, float y0, float x1, float y1, float r, uint32_t rgb, float a)
{
    box(layer, x0, y0, x1, y1, r, rgb, a, 0, 0.0f, 0.0f, 1.0f);
}

/* A ring round a box: its edge only. */
static void ring(int layer, float x0, float y0, float x1, float y1, float r, uint32_t rgb, float bw)
{
    box(layer, x0, y0, x1, y1, r, rgb, 0.0f, rgb, 1.0f, bw, 1.0f);
}

static void capsule(int layer, float ax, float ay, float bx, float by, float w, uint32_t rgb, float a)
{
    MenuQuad *q = quad(layer);
    float s = M.s;

    if (!q)
        return;
    q->rect[0] = ax * s; q->rect[1] = ay * s; q->rect[2] = bx * s; q->rect[3] = by * s;
    q->fill[0] = (float)((rgb >> 16) & 0xFF) / 255.0f;
    q->fill[1] = (float)((rgb >> 8) & 0xFF) / 255.0f;
    q->fill[2] = (float)(rgb & 0xFF) / 255.0f;
    q->fill[3] = a;
    q->shape[0] = w * 0.5f * s;
    q->shape[2] = 2.0f;
    q->shape[3] = 1.0f;
}

/* An arrow head pointing left (dir -1) or right (+1), centred at x, y. */
static void chevron(int layer, float x, float y, int dir, uint32_t rgb)
{
    float d = 2.5f * (float)dir;
    capsule(layer, x - d, y - 5.0f, x + d, y, 2.2f, rgb, 1.0f);
    capsule(layer, x + d, y, x - d, y + 5.0f, 2.2f, rgb, 1.0f);
}

/* The same on a button: `hh` half its height. */
static void arrow_head(int layer, float x, float y, int dir, float hh, uint32_t rgb)
{
    float d = hh * 0.5f * (float)dir;
    capsule(layer, x - d, y - hh, x + d, y, 2.8f, rgb, 1.0f);
    capsule(layer, x + d, y, x - d, y + hh, 2.8f, rgb, 1.0f);
}

/* A ring's wedge round (cx, cy) from radius r0 to r1, `mid_deg` its middle
 * clockwise from up and `half_deg` half its span. */
static void wedge(int layer, float cx, float cy, float r0, float r1, float mid_deg, float half_deg,
                  uint32_t rgb, float a)
{
    MenuQuad *q = quad(layer);
    float s = M.s;

    if (!q)
        return;
    q->rect[0] = cx * s; q->rect[1] = cy * s; q->rect[2] = r0 * s; q->rect[3] = r1 * s;
    q->fill[0] = (float)((rgb >> 16) & 0xFF) / 255.0f;
    q->fill[1] = (float)((rgb >> 8) & 0xFF) / 255.0f;
    q->fill[2] = (float)(rgb & 0xFF) / 255.0f;
    q->fill[3] = a;
    q->aux[0] = mid_deg * (float)M_PI / 180.0f;
    q->aux[1] = half_deg * (float)M_PI / 180.0f;
    q->shape[2] = 3.0f;
    q->shape[3] = 1.0f;
}

static int glyph_of(unsigned char b)
{
    if (b >= 32 && b <= 126) return b - 32;
    if (b == 0xB0) return 95;
    if (b == 0xB7) return 96;
    return -1;
}

/* A word of the game's or the table's in capitals reads better in
 * sentence case; short words and initialisms keep theirs. */
static void nice_case(char *out, size_t n, const char *in)
{
    static const char *const keep[] = { "HUD", "VR", "AO", "CPU", "GPU", "FPS", "LAN", "UI", NULL };
    size_t i, len = strlen(in);
    int lower = 0, first = 1;

    for (i = 0; i < len; i++)
        if (in[i] >= 'a' && in[i] <= 'z')
            lower = 1;
    snprintf(out, n, "%s", in);
    if (lower)
        return;
    for (i = 0; out[i];) {
        size_t w = 0, k;
        int slash = 0, kept = 0;
        while (out[i + w] && out[i + w] != ' ') {
            if (out[i + w] == '/') slash = 1;
            w++;
        }
        for (k = 0; keep[k]; k++)
            if (strlen(keep[k]) == w && !strncmp(out + i, keep[k], w))
                kept = 1;
        if (!kept && (w > 2 || slash))
            for (k = (first && !slash) ? 1 : 0; k < w; k++)
                if (out[i + k] >= 'A' && out[i + k] <= 'Z')
                    out[i + k] = (char)(out[i + k] + 32);
        if (w)
            first = 0;
        i += w;
        while (out[i] == ' ')
            i++;
    }
}

/* Text's width, design units; `track` is extra space after each glyph. */
static float text_w(int f, const char *t, float track)
{
    const VrFace *fc = &M.font.face[M.face_of[f]];
    float px = 0.0f, sc = M.scale_of[f];
    int k, n = 0;

    for (; *t; t++) {
        if ((k = glyph_of((unsigned char)*t)) < 0)
            continue;
        px += (float)fc->g[k].adv64 / 64.0f * sc + track * M.s;
        n++;
    }
    if (n)
        px -= track * M.s;
    return px / M.s;
}

/* The baseline that centres a line of capitals on y. */
static float mid(int f, float y)
{
    return y + k_faces[f].size * 0.355f;
}

/* Text from x on baseline `base`; its width back. */
static float text(int layer, int f, float x, float base, uint32_t rgb, float a, const char *t,
                  float track)
{
    const VrFace *fc = &M.font.face[M.face_of[f]];
    float s = M.s, sc = M.scale_of[f], pen = x * s, by = (float)floor(base * s + 0.5f), x0 = pen;
    int k;

    for (; *t; t++) {
        const VrGlyph *gl;
        if ((k = glyph_of((unsigned char)*t)) < 0)
            continue;
        gl = &fc->g[k];
        if (gl->w > 0 && gl->h > 0) {
            MenuQuad *q = quad(layer);
            float gx = sc == 1.0f ? (float)floor(pen + 0.5f) + (float)gl->left : pen + (float)gl->left * sc;
            float gy = by + (float)gl->top * sc;
            if (!q)
                break;
            q->rect[0] = gx;
            q->rect[1] = gy;
            q->rect[2] = gx + (float)gl->w * sc;
            q->rect[3] = gy + (float)gl->h * sc;
            q->fill[0] = (float)((rgb >> 16) & 0xFF) / 255.0f;
            q->fill[1] = (float)((rgb >> 8) & 0xFF) / 255.0f;
            q->fill[2] = (float)(rgb & 0xFF) / 255.0f;
            q->fill[3] = a;
            q->aux[0] = (float)gl->x;
            q->aux[1] = (float)gl->y;
            q->aux[2] = (float)(gl->x + gl->w);
            q->aux[3] = (float)(gl->y + gl->h);
            q->shape[2] = 1.0f;
        }
        pen += (float)gl->adv64 / 64.0f * sc + track * s;
    }
    return (pen - x0) / s;
}

static void text_right(int layer, int f, float right, float base, uint32_t rgb, const char *t)
{
    text(layer, f, right - text_w(f, t, 0.0f), base, rgb, 1.0f, t, 0.0f);
}

static void text_centre(int layer, int f, float cx, float base, uint32_t rgb, const char *t)
{
    text(layer, f, cx - text_w(f, t, 0.0f) * 0.5f, base, rgb, 1.0f, t, 0.0f);
}

/* ── the layout ── */

/* The design's colours. */
#define C_PANEL    0x121821u
#define C_PANEL_ED 0x2A3544u
#define C_RAIL     0x0D1219u
#define C_RAIL_ED  0x222C39u
#define C_CARD     0x18202Bu
#define C_CARD_ED  0x253141u
#define C_SEP      0x222D3Bu
#define C_WELL     0x0F151Du
#define C_BTN      0x16202Bu
#define C_BTN_ED   0x2E3B4Cu
#define C_TEXT     0xE8EDF2u
#define C_TEXT2    0xC7D0DBu
#define C_DIM      0x8B96A5u
#define C_CYAN     0x4CC3FFu
#define C_CYAN_TXT 0x04121Cu
#define C_VALUE    0xA5E2FFu
#define C_FOCUS    0x1F2C3Bu
#define C_OFF      0x2A3544u

/* The wide panel, VR_MENU_W x VR_MENU_H design units: the rail of pages
 * down the left; the page's cards in two columns, split between cards where
 * the taller column is shortest, scrolled together when they do not fit;
 * and a column at the right on the highlighted row (what it does, what it
 * is now), under the title's picture on a page that has one. */
#define P_X0 24.0f
#define P_Y0 24.0f
#define P_X1 (VR_MENU_W - 24.0f)
#define P_Y1 696.0f
#define RAIL_X1 198.0f
#define TAB_X0 32.0f                    /* a tab's place (its box 4 inside) */
#define TAB_X1 (RAIL_X1 - 8.0f)
#define V_TOP 98.0f                     /* the scrolled area */
#define V_BOT 646.0f
#define ROW_H 46.0f
#define COL_GAP 18.0f                   /* between the two columns of cards */
/* The right-hand column: what the highlighted row does, and the title's
 * picture (xbox_vr_page_canvas), CANVAS_MAX of its shapes at most. */
#define AB_W 316.0f
#define AB_X1 (P_X1 - 24.0f)
#define AB_X0 (AB_X1 - AB_W)
#define CANVAS_MAX 1600
/* The scroll bar, wide enough to be grabbed: a pill this wide left of the
 * right-hand column, the cards ending SB_GAP short of it on a page that
 * scrolls; its thumb at least SB_MIN tall. */
#define SB_X1 (AB_X0 - 14.0f)
#define SB_W 28.0f
#define SB_GAP 14.0f
#define SB_MIN 56.0f
/* The rail of pages scrolls when there are more tabs than fit between
 * RV_TOP and RV_BOT: a scroll bar as the rows' beside the tabs, the rail
 * RB_ADD wider for it. Tabs TAB_H apart (13 fit). */
#define RV_TOP 72.0f
#define RV_BOT 622.0f
#define TAB_H 42.0f
#define RB_ADD 38.0f

/* The rail's height with all its tabs, and whether it scrolls. */
static float rail_height(const VrMenuView *mv) { return TAB_H * (float)mv->ntabs + 2.0f; }
static int rail_scrolls(const VrMenuView *mv)
{
    return mv->ntabs > 0 && rail_height(mv) > RV_BOT - RV_TOP;
}
/* Where the rail ends and the page begins. */
static float rail_x1(const VrMenuView *mv) { return RAIL_X1 + (rail_scrolls(mv) ? RB_ADD : 0.0f); }

/* Where the drawn panel's controls are, for the pointer (vr_draw_menu_hit):
 * made as the panel is laid out, the scrolled rows clipped to what shows.
 * Looked up last first, so a row's own parts (its options, its track),
 * added after the row, win over it. */
#define HIT_MAX 192
static struct {
    float     r[4];
    VrMenuHit h;
} g_hit[HIT_MAX], g_hit_next[HIT_MAX];
static int g_nhit, g_nhit_next, g_hit_on;

static void hit_add(int kind, int row, int arg, float x0, float y0, float x1, float y1, float t0,
                    float t1, int scrolled)
{
    if (!g_hit_on || g_nhit_next >= HIT_MAX)
        return;
    if (scrolled == 2) {                /* the rail's tabs */
        if (y0 < RV_TOP) y0 = RV_TOP;
        if (y1 > RV_BOT) y1 = RV_BOT;
    } else if (scrolled) {
        if (y0 < V_TOP) y0 = V_TOP;
        if (y1 > V_BOT) y1 = V_BOT;
    }
    if (y1 <= y0 || x1 <= x0)
        return;
    g_hit_next[g_nhit_next].r[0] = x0;
    g_hit_next[g_nhit_next].r[1] = y0;
    g_hit_next[g_nhit_next].r[2] = x1;
    g_hit_next[g_nhit_next].r[3] = y1;
    g_hit_next[g_nhit_next].h.kind = kind;
    g_hit_next[g_nhit_next].h.row = row;
    g_hit_next[g_nhit_next].h.arg = arg;
    g_hit_next[g_nhit_next].h.t0 = t0;
    g_hit_next[g_nhit_next].h.t1 = t1;
    g_hit_next[g_nhit_next].h.mid = 0.0f;
    g_nhit_next++;
}

int vr_draw_menu_hit(float x, float y, VrMenuHit *out)
{
    int i;

    for (i = g_nhit - 1; i >= 0; i--) {
        if (x >= g_hit[i].r[0] && x <= g_hit[i].r[2] && y >= g_hit[i].r[1] && y <= g_hit[i].r[3]) {
            *out = g_hit[i].h;
            return 1;
        }
    }
    memset(out, 0, sizeof *out);
    return 0;
}

/* Text wrapped at word breaks to `width`, from (x, base), a line every `lh`,
 * no line below `bottom`; the baseline after the last line back. */
static float text_wrap(int L, int f, float x, float base, float width, float lh, float bottom,
                       uint32_t rgb, const char *t)
{
    char line[200];

    while (*t == ' ')
        t++;
    while (*t && base <= bottom) {
        size_t take = 0, len = 0;
        const char *q = t;
        for (;;) {
            const char *e = q;
            while (*e && *e != ' ')
                e++;
            len = (size_t)(e - t);
            if (len >= sizeof line)
                break;
            memcpy(line, t, len);
            line[len] = 0;
            if (take && text_w(f, line, 0.0f) > width)
                break;
            take = len;
            if (!*e)
                break;
            q = e + 1;
        }
        if (!take)                      /* one word longer than a line can hold */
            take = len < sizeof line ? len : sizeof line - 1;
        memcpy(line, t, take);
        line[take] = 0;
        text(L, f, x, base, rgb, 1.0f, line, 0.0f);
        t += take;
        while (*t == ' ')
            t++;
        base += lh;
    }
    return base;
}

/* A row's label, then its note dim after it; the end of them back. */
static float row_label(int L, const VrMenuView *mv, int i, float x, float cy)
{
    char t[VR_MENU_CHARS + 1];
    uint32_t col = mv->rgb[i] && mv->rgb[i] != 0x9AA0A8 ? mv->rgb[i]
                 : mv->kind[i] == VR_ROW_FIXED ? C_TEXT2 : C_TEXT;
    float end;

    nice_case(t, sizeof t, mv->label[i]);
    end = x + text(L, F_LABEL, x, mid(F_LABEL, cy), col, 1.0f, t, 0.0f);
    if (mv->note[i][0]) {
        char n[20];
        nice_case(n, sizeof n, mv->note[i]);
        end += 10.0f + text(L, F_OPT, end + 10.0f, mid(F_LABEL, cy), C_DIM, 1.0f, n, 0.0f);
    }
    return end;
}

/* A row's control, right-aligned at rx, after a label ending at lend. */
static void row_control(int L, const VrMenuView *mv, int i, float lend, float rx, float cy, int lit)
{
    char v[VR_MENU_VALUE + 8];
    int k;

    nice_case(v, sizeof v, mv->value[i]);
    switch (mv->ctl[i]) {
    case VR_CTL_TOGGLE: {
        float x0 = rx - 46.0f;
        /* The switch itself flips it (the row's name only picks the row
         * out, vr_core.c menu_input): its box and a margin round it. */
        hit_add(VR_HIT_RIGHT, i, 0, x0 - 10.0f, cy - 18.0f, rx + 6.0f, cy + 18.0f, 0, 0, 1);
        fill_box(L, x0, cy - 13.0f, rx, cy + 13.0f, 13.0f, mv->on[i] ? C_CYAN : C_OFF, 1.0f);
        if (mv->on[i])
            fill_box(L, rx - 23.0f, cy - 10.0f, rx - 3.0f, cy + 10.0f, 10.0f, C_CYAN_TXT, 1.0f);
        else
            fill_box(L, x0 + 3.0f, cy - 10.0f, x0 + 23.0f, cy + 10.0f, 10.0f, C_DIM, 1.0f);
        return;
    }
    case VR_CTL_CHOICE: {
        float w[VR_MENU_OPTS], total = 8.0f;
        int n = mv->nopt[i];
        for (k = 0; k < n; k++) {
            char o[16];
            nice_case(o, sizeof o, mv->opt[i][k]);
            w[k] = text_w(F_OPT, o, 0.0f) + 22.0f;
            total += w[k] + (k ? 4.0f : 0.0f);
        }
        if (n > 0 && rx - total >= lend + 20.0f) {
            /* The options side by side, the set one filled. */
            float x = rx - total + 4.0f;
            fill_box(L, rx - total, cy - 18.0f, rx, cy + 18.0f, 10.0f, C_WELL, 1.0f);
            for (k = 0; k < n; k++) {
                char o[16];
                int cur = k == mv->cur[i];
                nice_case(o, sizeof o, mv->opt[i][k]);
                hit_add(VR_HIT_OPT, i, k, x - 2.0f, cy - 18.0f, x + w[k] + 2.0f, cy + 18.0f, 0, 0, 1);
                if (cur)
                    fill_box(L, x, cy - 14.0f, x + w[k], cy + 14.0f, 7.0f, C_CYAN, 1.0f);
                text_centre(L, F_OPT, x + w[k] * 0.5f, mid(F_OPT, cy), cur ? C_CYAN_TXT : C_TEXT2, o);
                x += w[k] + 4.0f;
            }
            return;
        }
        {
            /* The value between arrows. */
            float tw = text_w(F_VALUE, v, 0.0f), bw = tw + 64.0f;
            uint32_t arrow = lit ? C_CYAN : C_DIM;
            if (bw < 132.0f) bw = 132.0f;
            if (bw > rx - lend - 12.0f && rx - lend - 12.0f > 132.0f)
                bw = rx - lend - 12.0f;
            hit_add(VR_HIT_LEFT, i, 0, rx - bw, cy - 18.0f, rx - bw * 0.5f, cy + 18.0f, 0, 0, 1);
            hit_add(VR_HIT_RIGHT, i, 0, rx - bw * 0.5f, cy - 18.0f, rx, cy + 18.0f, 0, 0, 1);
            fill_box(L, rx - bw, cy - 18.0f, rx, cy + 18.0f, 10.0f, C_WELL, 1.0f);
            chevron(L, rx - bw + 16.0f, cy, -1, arrow);
            chevron(L, rx - 16.0f, cy, 1, arrow);
            text_centre(L, F_VALUE, rx - bw * 0.5f, mid(F_VALUE, cy), C_VALUE, v);
        }
        return;
    }
    case VR_CTL_SLIDER: {
        /* With arrows (the NETWORK page's address), the slider stays, with
         * a step button at each end of the track, STEP_SP from it: the bar
         * for the rough number, an arrow for the exact one. */
#define STEP_BW 38.0f
#define STEP_SP 16.0f
        float x1 = rx - 72.0f - 12.0f, x0 = lend + 16.0f, fx, f0, grab = 14.0f;
        if (x0 < rx - 260.0f) x0 = rx - 260.0f;         /* the tracks line up */
        if (mv->arrows[i]) {
            /* The number beside it is short, or the buttons would leave no
             * bar: its room is its own width (52 at least, so a number
             * growing a digit does not move the bar). */
            float vw = text_w(F_VALUE, v, 0.0f) + 14.0f, left = lend + 14.0f;
            if (vw < 52.0f) vw = 52.0f;
            if (left < rx - 300.0f) left = rx - 300.0f;
            x1 = rx - vw - STEP_BW - STEP_SP;
            x0 = left + STEP_BW + STEP_SP;
            grab = STEP_SP - 6.0f;      /* the track's place ends where a button's begins */
        }
        if (x1 - x0 < 60.0f) x0 = x1 - 60.0f;
        fx = x0 + (x1 - x0) * mv->frac[i];
        f0 = x0 + (x1 - x0) * mv->frac0[i];
        hit_add(VR_HIT_SLIDER, i, 0, x0 - grab, cy - 20.0f, x1 + grab, cy + 20.0f, x0, x1, 1);
        if (mv->arrows[i]) {
            /* Each a place of its own for the pointer, a little larger than
             * it is drawn; the one under the dot is ringed, the one a
             * trigger holds is filled, and the one that can go no further
             * (the bar at that end) is dim. */
            int side;
            for (side = 0; side < 2; side++) {
                int dir = side ? 1 : -1;
                float bx0 = side ? x1 + STEP_SP : x0 - STEP_SP - STEP_BW, bx1 = bx0 + STEP_BW;
                int end = side ? mv->frac[i] >= 1.0f : mv->frac[i] <= 0.0f;
                int held = !end && mv->step_arg == dir && mv->step_row == i;
                int over = !end && mv->ptr_on && mv->ptr_x >= bx0 - 6.0f && mv->ptr_x <= bx1 + 6.0f &&
                           mv->ptr_y >= cy - 21.0f && mv->ptr_y <= cy + 21.0f &&
                           mv->ptr_y >= V_TOP && mv->ptr_y <= V_BOT;
                uint32_t ink = end ? C_OFF : held ? C_CYAN_TXT : (lit || over) ? C_CYAN : C_TEXT2;
                hit_add(VR_HIT_STEP, i, dir, bx0 - 6.0f, cy - 21.0f, bx1 + 6.0f, cy + 21.0f, 0, 0, 1);
                box(L, bx0, cy - 17.0f, bx1, cy + 17.0f, 9.0f, held ? C_CYAN : over ? C_FOCUS : C_BTN, 1.0f,
                    over || held ? C_CYAN : C_BTN_ED, 1.0f, over ? 2.0f : 1.0f, 1.0f);
                arrow_head(L, (bx0 + bx1) * 0.5f, cy, dir, 7.0f, ink);
            }
        }
#undef STEP_BW
#undef STEP_SP
        fill_box(L, x0, cy - 4.0f, x1, cy + 4.0f, 4.0f, C_WELL, 1.0f);
        if (fx > f0 + 0.5f)
            fill_box(L, f0, cy - 4.0f, fx, cy + 4.0f, 4.0f, C_CYAN, 1.0f);
        else if (fx < f0 - 0.5f)
            fill_box(L, fx, cy - 4.0f, f0, cy + 4.0f, 4.0f, C_CYAN, 1.0f);
        if (mv->frac0[i] > 0.0f)
            fill_box(L, f0 - 1.0f, cy - 7.0f, f0 + 1.0f, cy + 7.0f, 1.0f, C_DIM, 1.0f);
        box(L, fx - 10.0f, cy - 10.0f, fx + 10.0f, cy + 10.0f, 10.0f, C_TEXT, 1.0f, C_CYAN, 1.0f,
            lit ? 4.0f : 3.0f, 1.0f);
        text_right(L, F_VALUE, rx, mid(F_VALUE, cy), C_VALUE, v);
        return;
    }
    case VR_CTL_PROGRESS: {
        /* A chunky bar filled to frac, the title's text after it. */
        float tw = v[0] ? text_w(F_VALUE, v, 0.0f) + 14.0f : 0.0f, x1 = rx - tw, x0 = lend + 16.0f;
        if (x1 - x0 < 90.0f)
            x0 = x1 - 90.0f;
        fill_box(L, x0, cy - 9.0f, x1, cy + 9.0f, 9.0f, C_WELL, 1.0f);
        if (mv->frac[i] > 0.0f)
            fill_box(L, x0, cy - 9.0f, x0 + (x1 - x0) * mv->frac[i], cy + 9.0f, 9.0f, C_CYAN, 1.0f);
        if (v[0])
            text_right(L, F_VALUE, rx, mid(F_VALUE, cy), C_VALUE, v);
        return;
    }
    default:
        if (v[0])
            text_right(L, F_VALUE, rx, mid(F_VALUE, cy),
                       mv->kind[i] == VR_ROW_FIXED ? C_TEXT2 : C_VALUE, v);
        return;
    }
}

/* Rows i0..i1 of the page, from y (content units, 0 at the top of the
 * scrolled area), drawn when `draw`; the height back, and where the
 * highlighted row is if it is among them (its top including a heading above
 * it, and its bottom; -1 when not). */
static float menu_rows(const VrMenuView *mv, int i0, int i1, float cx0, float cx1, float off, int draw,
                       float *sel_top, float *sel_bot)
{
    const int L = 1;
    float y = 0.0f, card_top = 0.0f;
    MenuQuad *card = NULL;
    int i, in_card = 0, first_row = 1;
    float head_top = -1.0f;

#define CLOSE_CARD() do { if (in_card) { y += 6.0f; \
        if (card) { card->rect[3] = (y + off) * M.s; } in_card = 0; card = NULL; y += 14.0f; } } while (0)
    *sel_top = *sel_bot = -1.0f;
    for (i = i0; i < i1 && i < mv->n; i++) {
        int lit = i == mv->sel, ctl = mv->ctl[i];
        float cy;

        if (ctl == VR_CTL_PAGE || ctl == VR_CTL_RESUME || mv->kind[i] == VR_ROW_TABS)
            continue;
        if (mv->section[i][0]) {
            CLOSE_CARD();
            head_top = y;
            if (mv->section[i][0] != ' ') {
                if (draw)
                    text(L, F_SECTION, cx0 + 2.0f, y + off + 11.0f, C_DIM, 1.0f, mv->section[i], 1.5f);
                y += 15.0f + 10.0f;
            }
        }
        if (ctl == VR_CTL_BUTTON) {
            /* This button and the ones after it, side by side. */
            int k, nb = 1;
            float bw, x;
            CLOSE_CARD();
            while (nb < 3 && i + nb < i1 && i + nb < mv->n && mv->ctl[i + nb] == VR_CTL_BUTTON &&
                   !mv->section[i + nb][0])
                nb++;
            bw = (cx1 - cx0 - 10.0f * (float)(nb - 1)) / (float)nb;
            for (k = 0, x = cx0; k < nb; k++, x += bw + 10.0f) {
                int j = i + k, on = j == mv->sel;
                if (on) {
                    *sel_top = head_top >= 0.0f ? head_top : y;
                    *sel_bot = y + 44.0f;
                }
                if (draw) {
                    char t[VR_MENU_CHARS + 1], val[VR_MENU_VALUE + 1];
                    float tw, vw = 0.0f, tx;
                    uint32_t fill = on ? C_FOCUS : C_BTN, edge = on ? C_CYAN : C_BTN_ED;
                    uint32_t ink = mv->rgb[j] ? mv->rgb[j] : C_TEXT, ink2 = C_DIM;
                    if (mv->tint[j]) {
                        /* A button of its own colour (PAGE LOCK on): filled with
                         * it, darkened, and edged with it -- cyan still when
                         * highlighted. */
                        fill = mix_rgb(C_BTN, mv->tint[j], on ? 0.55f : 0.40f);
                        if (!on)
                            edge = mv->tint[j];
                        ink2 = mix_rgb(C_TEXT, mv->tint[j], 0.35f);
                    }
                    hit_add(VR_HIT_ROW, j, 0, x, y + off, x + bw, y + off + 44.0f, 0, 0, 1);
                    box(L, x, y + off, x + bw, y + off + 44.0f, 12.0f, fill, 1.0f, edge, 1.0f,
                        on || mv->tint[j] ? 2.0f : 1.0f, 1.0f);
                    nice_case(t, sizeof t, mv->label[j]);
                    nice_case(val, sizeof val, mv->value[j]);
                    tw = text_w(F_VALUE, t, 0.0f);
                    if (val[0])
                        vw = 8.0f + text_w(F_OPT, val, 0.0f);
                    if (tw + vw > bw - 16.0f)
                        vw = 0.0f;              /* no room for what it did: the label alone */
                    tx = x + (bw - tw - vw) * 0.5f;
                    text(L, F_VALUE, tx, mid(F_VALUE, y + off + 22.0f), ink, 1.0f, t, 0.0f);
                    if (vw > 0.0f)
                        text(L, F_OPT, tx + tw + 8.0f, mid(F_VALUE, y + off + 22.0f), ink2, 1.0f, val, 0.0f);
                }
            }
            y += 44.0f + 14.0f;
            i += nb - 1;
            head_top = -1.0f;
            continue;
        }
        if (!mv->label[i][0] && !mv->value[i][0]) {
            if (in_card)
                y += 10.0f;                 /* a gap the view left */
            continue;
        }
        if (!in_card) {
            in_card = 1;
            first_row = 1;
            card_top = y;
            if (draw)
                card = box(L, cx0, y + off, cx1, y + off + 100.0f, 16.0f, C_CARD, 1.0f, C_CARD_ED, 1.0f,
                           1.0f, 1.0f);
            y += 6.0f;
        }
        cy = y + ROW_H * 0.5f;
        if (lit) {
            *sel_top = head_top >= 0.0f ? head_top : (first_row ? card_top : y);
            *sel_bot = y + ROW_H + 6.0f;
        }
        if (draw) {
            float lx = cx0 + 16.0f, rx = cx1 - 16.0f, lend;
            if (mv->kind[i] == VR_ROW_ITEM)
                hit_add(VR_HIT_ROW, i, 0, cx0, y + off, cx1, y + off + ROW_H, 0, 0, 1);
            if (!first_row && !lit && i > 0 && mv->sel != i - 1)
                fill_box(L, lx, y + off - 0.5f, rx, y + off + 0.5f, 0.0f, C_SEP, 1.0f);
            if (lit)
                box(L, cx0 + 5.0f, y + off + 1.0f, cx1 - 5.0f, y + off + ROW_H - 1.0f, 11.0f, C_FOCUS, 1.0f,
                    C_CYAN, 1.0f, 2.0f, 1.0f);
            if (mv->kind[i] == VR_ROW_INFO && !mv->value[i][0]) {
                char t[VR_MENU_CHARS + 1];
                nice_case(t, sizeof t, mv->label[i]);
                text(L, F_OPT, lx, mid(F_OPT, cy + off), C_DIM, 1.0f, t, 0.0f);
            } else {
                lend = row_label(L, mv, i, lx, cy + off);
                row_control(L, mv, i, lend, rx, cy + off, lit);
            }
        }
        y += ROW_H;
        first_row = 0;
        head_top = -1.0f;
    }
    CLOSE_CARD();
#undef CLOSE_CARD
    return y > 14.0f ? y - 14.0f : y;
}

/* The page's cards in two columns between x0 and x1: the rows before
 * `split` on the left, the rest on the right, split at a card's heading
 * where the taller column is shortest (and the left one the fuller on a
 * tie). The taller column's height back, and where the highlighted row is. */
static int g_split;

static float menu_cols(const VrMenuView *mv, float x0, float x1, float off, int draw, float *st, float *sb)
{
    float cw = (x1 - x0 - COL_GAP) * 0.5f, h1, h2, t0, t1, u0, u1;

    if (!draw) {
        float best = 1e9f;
        int i, was = g_hit_on;
        g_hit_on = 0;
        g_split = mv->n;
        for (i = 1; i <= mv->n; i++) {
            float a, b, m;
            if (i < mv->n && !mv->section[i][0])
                continue;
            a = menu_rows(mv, 0, i, x0, x0 + cw, 0.0f, 0, &t0, &t1);
            b = menu_rows(mv, i, mv->n, x0, x0 + cw, 0.0f, 0, &t0, &t1);
            m = a > b ? a : b;
            if (m <= best) {
                best = m;
                g_split = i;
            }
        }
        g_hit_on = was;
    }
    h1 = menu_rows(mv, 0, g_split, x0, x0 + cw, off, draw, &t0, &t1);
    h2 = menu_rows(mv, g_split, mv->n, x1 - cw, x1, off, draw, &u0, &u1);
    *st = t0 >= 0.0f ? t0 : u0;
    *sb = t0 >= 0.0f ? t1 : u1;
    return h1 > h2 ? h1 : h2;
}

/* The hints along the foot: "key|what" pairs, two spaces apart. */
static void menu_hints(int L, const VrMenuView *mv, float x, float base)
{
    int h;

    for (h = 0; h < 2; h++) {
        const char *p = mv->help[h];
        while (*p) {
            char key[24], what[32];
            size_t k = 0, w = 0;
            while (*p == ' ') p++;
            if (!*p) break;
            while (*p && *p != '|' && !(p[0] == ' ' && p[1] == ' ') && k + 1 < sizeof key)
                key[k++] = *p++;
            key[k] = 0;
            if (*p == '|') {
                p++;
                while (*p && !(p[0] == ' ' && p[1] == ' ') && w + 1 < sizeof what)
                    what[w++] = *p++;
            }
            what[w] = 0;
            x += text(L, F_HINT_B, x, base, C_TEXT, 1.0f, key, 0.0f);
            if (what[0])
                x += 5.0f + text(L, F_HINT, x + 5.0f, base, C_DIM, 1.0f, what, 0.0f);
            x += 22.0f;
        }
    }
}

/* The right-hand column: the title's picture when the page has one, then
 * the highlighted row (or the page): its name, what it does, what it is. */
static void menu_about(const VrMenuView *mv, int page_lit)
{
    const int L = 0;
    float tx = AB_X0 + 18.0f, tw = AB_W - 36.0f, y, base;
    char t[VR_MENU_CHARS + 1], now[VR_MENU_VALUE + 8];

    box(L, AB_X0, V_TOP, AB_X1, V_BOT, 16.0f, C_CARD, 1.0f, C_CARD_ED, 1.0f, 1.0f, 1.0f);
    nice_case(t, sizeof t, mv->about_title);
    nice_case(now, sizeof now, mv->about_now);
    if (mv->has_canvas) {
        /* The picture, square, the column's width; the row smaller below. */
        float c0 = AB_X0 + 14.0f, c1 = AB_X1 - 14.0f, cs = c1 - c0, cy0 = V_TOP + 34.0f, cy1 = cy0 + cs;
        int k, n = mv->nshapes < CANVAS_MAX ? mv->nshapes : CANVAS_MAX;
        text(L, F_SECTION, tx, V_TOP + 22.0f, C_DIM, 1.0f, mv->canvas_head[0] ? mv->canvas_head : "PREVIEW",
             1.5f);
        fill_box(L, c0, cy0, c1, cy1, 10.0f, C_WELL, 1.0f);
        for (k = 0; k < n && mv->shapes; k++) {
            const XboxVrShape *sh = &mv->shapes[k];
            float a0 = c0 + sh->x0 * cs, b0 = cy0 + sh->y0 * cs, a1 = c0 + sh->x1 * cs, b1 = cy0 + sh->y1 * cs;
            if (a1 <= a0 || b1 <= b0 || sh->alpha <= 0.0f)
                continue;
            fill_box(L, a0, b0, a1, b1, sh->round * cs, sh->rgb & 0xFFFFFFu, sh->alpha > 1.0f ? 1.0f : sh->alpha);
        }
        if (mv->canvas_caption[0])
            text_wrap(L, F_OPT, tx, cy1 + 20.0f, tw, 17.0f, cy1 + 37.0f, C_TEXT2, mv->canvas_caption);
        y = cy1 + 46.0f;
        fill_box(L, tx, y, AB_X1 - 18.0f, y + 1.0f, 0.0f, C_SEP, 1.0f);
        if (t[0])
            text(L, F_LABEL, tx, mid(F_LABEL, y + 20.0f), C_TEXT, 1.0f, t, 0.0f);
        base = text_wrap(L, F_OPT, tx, y + 50.0f, tw, 18.0f, V_BOT - (now[0] ? 40.0f : 14.0f), C_TEXT2,
                         mv->about);
        (void)base;
    } else {
        text(L, F_SECTION, tx, V_TOP + 26.0f, C_DIM, 1.0f, page_lit ? "ABOUT THIS PAGE" : "ABOUT THIS SETTING",
             1.5f);
        base = text_wrap(L, F_ABOUT, tx, V_TOP + 66.0f, tw, 28.0f, V_TOP + 66.0f + 28.0f, C_TEXT, t);
        text_wrap(L, F_BODY, tx, base + 8.0f, tw, 23.0f, V_BOT - (now[0] ? 70.0f : 20.0f), C_TEXT2, mv->about);
    }
    if (now[0]) {
        float w;
        fill_box(L, tx, V_BOT - 46.0f, AB_X1 - 18.0f, V_BOT - 45.0f, 0.0f, C_SEP, 1.0f);
        w = text(L, F_OPT, tx, V_BOT - 18.0f, C_DIM, 1.0f, "Now", 0.0f);
        text(L, F_VALUE, tx + w + 10.0f, V_BOT - 18.0f, C_VALUE, 1.0f, now, 0.0f);
    }
}

static void menu_layout(const VrMenuView *mv)
{
    int i, rail = mv->ntabs > 0, page_lit = 0, resume_row = -1;
    float rx1 = rail_x1(mv);
    float cx0 = rail ? rx1 + 24.0f : P_X0 + 24.0f, cx1 = AB_X0 - 22.0f;
    float h, st, sb, vh = V_BOT - V_TOP;

    M.nq[0] = M.nq[1] = M.nq[2] = M.nq[3] = 0;
    g_nhit_next = 0;
    g_hit_on = 1;
    for (i = 0; i < mv->n; i++) {
        if (mv->ctl[i] == VR_CTL_PAGE && i == mv->sel)
            page_lit = 1;
        if (mv->ctl[i] == VR_CTL_RESUME)
            resume_row = i;
    }

    /* The panel, with a soft shadow round it. */
    fill_box(0, P_X0 + 4.0f, P_Y0 + 10.0f, P_X1 - 4.0f, P_Y1 + 10.0f, 28.0f, 0x000000, 0.55f);
    M.q[0][M.nq[0] - 1].shape[3] = 36.0f * M.s;
    box(0, P_X0, P_Y0, P_X1, P_Y1, 28.0f, C_PANEL, 0.97f, C_PANEL_ED, 1.0f, 1.0f, 1.0f);

    if (rail) {
        float rh = rail_height(mv), rvh = RV_BOT - RV_TOP;
        fill_box(0, P_X0 + 1.0f, P_Y0 + 1.0f, rx1 + 28.0f, P_Y1 - 1.0f, 27.0f, C_RAIL, 1.0f);
        fill_box(0, rx1, P_Y0 + 1.0f, rx1 + 29.0f, P_Y1 - 1.0f, 0.0f, C_PANEL, 1.0f);
        fill_box(0, rx1, P_Y0 + 1.0f, rx1 + 1.0f, P_Y1 - 1.0f, 0.0f, C_RAIL_ED, 1.0f);
        /* Over a game that goes on (a network game), the rail says so: the
         * player is not safe behind this menu. */
        text(0, F_RAILHEAD, P_X0 + 22.0f, mid(F_RAILHEAD, 54.0f), C_DIM, 1.0f,
             mv->live ? "GAME RUNNING" : "VR MENU", 2.0f);
        /* Scrolled: to where its bar is held, or left where the bar put it
         * while the page stays the same, or else to keep this page's tab
         * in view. */
        if (!rail_scrolls(mv)) {
            M.rscroll = M.rscroll_to = 0.0f;
            M.rmanual = 0;
        } else {
            float ts = TAB_H * (float)mv->tab, tb = ts + TAB_H + 2.0f;
            if (mv->tab_scroll_set >= 0.0f) {
                M.rscroll_to = M.rscroll = mv->tab_scroll_set * (rh - rvh);
                M.rmanual = 1;
                M.rmanual_tab = mv->tab;
            } else if (!M.rmanual || M.rmanual_tab != mv->tab) {
                M.rmanual = 0;
                if (ts - M.rscroll_to < 0.0f) M.rscroll_to = ts;
                if (tb - M.rscroll_to > rvh) M.rscroll_to = tb - rvh;
            }
            if (M.rscroll_to > rh - rvh) M.rscroll_to = rh - rvh;
            if (M.rscroll_to < 0.0f) M.rscroll_to = 0.0f;
            M.rscroll += (M.rscroll_to - M.rscroll) * 0.35f;
            if (fabsf(M.rscroll_to - M.rscroll) < 0.25f)
                M.rscroll = M.rscroll_to;
        }
        for (i = 0; i < mv->ntabs; i++) {
            float y = RV_TOP + 4.0f + TAB_H * (float)i - M.rscroll, th = TAB_H - 6.0f;
            int cur = i == mv->tab;
            if (y + th + 4.0f < RV_TOP || y - 4.0f > RV_BOT)
                continue;
            hit_add(VR_HIT_TAB, -1, i, TAB_X0, y - 3.0f, TAB_X1, y + th + 3.0f, 0, 0, 2);
            if (i > 0 && mv->tab_group[i] != mv->tab_group[i - 1])
                fill_box(3, TAB_X0 + 14.0f, y - 3.75f, TAB_X1 - 14.0f, y - 2.25f, 0.0f, C_PANEL_ED, 1.0f);
            if (cur)
                fill_box(3, TAB_X0 + 4.0f, y, TAB_X1 - 4.0f, y + th, 12.0f, C_CYAN, 1.0f);
            if (cur && page_lit)
                ring(3, TAB_X0, y - 4.0f, TAB_X1, y + th + 4.0f, 15.0f, C_TEXT, 2.0f);
            text(3, F_RAIL, TAB_X0 + 16.0f, mid(F_RAIL, y + th * 0.5f), cur ? C_CYAN_TXT : C_TEXT2, 1.0f,
                 mv->tabs[i], 0.0f);
            if (cur && page_lit)
                chevron(3, TAB_X1 - 16.0f, y + th * 0.5f, 1, C_CYAN_TXT);
        }
        if (rail_scrolls(mv)) {
            /* The edges fade where there is more; the bar as the rows'. */
            float bx0 = TAB_X1 + 2.0f, bx1 = bx0 + SB_W, th, c, lo, hi, t0, t1;
            int over = 0, held = mv->tab_scroll_set >= 0.0f, k;
            uint32_t fill = C_DIM;
            if (M.rscroll > 0.5f) {
                fill_box(2, P_X0 + 6.0f, RV_TOP - 12.0f, bx0 - 4.0f, RV_TOP, 0.0f, C_RAIL, 1.0f);
                M.q[2][M.nq[2] - 1].shape[3] = 20.0f * M.s;
            }
            if (M.rscroll < rh - rvh - 0.5f) {
                fill_box(2, P_X0 + 6.0f, RV_BOT, bx0 - 4.0f, RV_BOT + 12.0f, 0.0f, C_RAIL, 1.0f);
                M.q[2][M.nq[2] - 1].shape[3] = 20.0f * M.s;
            }
            th = rvh * (rvh / rh);
            if (th < SB_MIN)
                th = SB_MIN;
            lo = RV_TOP + th * 0.5f;
            hi = RV_BOT - th * 0.5f;
            c = lo + (hi - lo) * (M.rscroll / (rh - rvh));
            t0 = c - th * 0.5f;
            t1 = c + th * 0.5f;
            if (mv->ptr_on && mv->ptr_x >= bx0 - 6.0f && mv->ptr_x <= bx1 + 8.0f &&
                mv->ptr_y >= RV_TOP && mv->ptr_y <= RV_BOT)
                over = 1;
            fill_box(0, bx0, RV_TOP, bx1, RV_BOT, SB_W * 0.5f, C_WELL, 1.0f);
            ring(0, bx0, RV_TOP, bx1, RV_BOT, SB_W * 0.5f, C_RAIL_ED, 1.5f);
            if (held)
                fill = C_CYAN;
            else if (over)
                fill = C_TEXT2;
            box(2, bx0 + 2.0f, t0, bx1 - 2.0f, t1, SB_W * 0.5f - 2.0f, fill, 1.0f,
                C_CYAN, over && !held ? 1.0f : 0.0f, 2.0f, 1.0f);
            for (k = -1; k <= 1; k++)
                fill_box(2, bx0 + 8.0f, c + 7.0f * (float)k - 1.25f, bx1 - 8.0f,
                         c + 7.0f * (float)k + 1.25f, 1.25f, held ? C_CYAN_TXT : C_PANEL, 0.85f);
            hit_add(VR_HIT_TAB_SCROLL, -1, 0, bx0 - 6.0f, RV_TOP, bx1 + 8.0f, RV_BOT, lo, hi, 0);
            hit_add(VR_HIT_TAB_THUMB, -1, 0, bx0 - 6.0f, t0 - 6.0f, bx1 + 8.0f, t1 + 6.0f, lo, hi, 0);
            if (g_hit_on && g_nhit_next > 0 && g_hit_next[g_nhit_next - 1].h.kind == VR_HIT_TAB_THUMB)
                g_hit_next[g_nhit_next - 1].h.mid = c;
        }
        if (resume_row >= 0) {
            int on = resume_row == mv->sel;
            hit_add(VR_HIT_ROW, resume_row, 0, TAB_X0, 628.0f, TAB_X1, 678.0f, 0, 0, 0);
            box(0, TAB_X0 + 4.0f, 632.0f, TAB_X1 - 4.0f, 674.0f, 12.0f, on ? C_FOCUS : C_BTN, 1.0f,
                on ? C_CYAN : C_BTN_ED, 1.0f, on ? 2.0f : 1.0f, 1.0f);
            text_centre(0, F_VALUE, (TAB_X0 + TAB_X1) * 0.5f, mid(F_VALUE, 653.0f), C_TEXT, "Resume");
        }
    }

    /* The title, and what the page holds beside it. */
    {
        char t[VR_MENU_CHARS + 1];
        float w;
        nice_case(t, sizeof t, mv->title);
        w = text(2, F_TITLE, cx0, 76.0f, C_TEXT, 1.0f, t, 0.0f);
        if (mv->subtitle[0])
            text(2, F_SUB, cx0 + w + 18.0f, 76.0f, C_DIM, 1.0f, mv->subtitle, 0.0f);
    }
    if (mv->about_title[0] || mv->has_canvas)
        menu_about(mv, page_lit);

    /* The cards: measured, scrolled to keep the highlighted row in view,
     * then drawn. A page that scrolls has the scroll bar at the cards'
     * right, the cards narrower for it. */
    g_hit_on = 0;                       /* measured only */
    h = menu_cols(mv, cx0, cx1, 0.0f, 0, &st, &sb);
    if (h > vh) {
        cx1 = SB_X1 - SB_W - SB_GAP;
        h = menu_cols(mv, cx0, cx1, 0.0f, 0, &st, &sb);
    }
    g_hit_on = 1;
    M.nq[1] = 0;
    if (M.scroll_page != mv->tab) {
        M.scroll_page = mv->tab;
        M.scroll = M.scroll_to = 0.0f;
        M.manual = 0;
    }
    if (M.manual && !mv->ptr_sel && mv->sel != M.manual_sel)
        M.manual = 0;                   /* the stick moved the highlight: kept in view again */
    if (h <= vh)
        M.scroll_to = 0.0f;
    else if (mv->scroll_set >= 0.0f) {
        /* The scroll bar held: the cards go where the hand puts it. */
        M.scroll_to = M.scroll = mv->scroll_set * (h - vh);
        M.manual = 1;
        M.manual_sel = mv->sel;
    } else if (mv->ptr_sel || M.manual) {
        /* The pointer put the highlight there, or the scroll bar the cards:
         * they stay put. */
        if (M.scroll_to > h - vh) M.scroll_to = h - vh;
    } else if (st >= 0.0f) {
        /* Rows that cannot be highlighted after the last one that can (the
         * PERFORMANCE page's NOW card) come into view with it: nothing
         * else scrolls to them. */
        for (i = mv->sel + 1; i < mv->n; i++)
            if (mv->kind[i] == VR_ROW_ITEM && mv->ctl[i] != VR_CTL_RESUME)
                break;
        if (i >= mv->n && h - st <= vh && mv->sel < g_split)
            ;                           /* the left column: its rows end with it */
        else if (i >= mv->n && h - st <= vh)
            sb = h;
        if (st - M.scroll_to < 0.0f) M.scroll_to = st;
        if (sb - M.scroll_to > vh) M.scroll_to = sb - vh;
        if (M.scroll_to > h - vh) M.scroll_to = h - vh;
        if (M.scroll_to < 0.0f) M.scroll_to = 0.0f;
    } else if (page_lit)
        M.scroll_to = 0.0f;
    M.scroll += (M.scroll_to - M.scroll) * 0.35f;
    if (fabsf(M.scroll_to - M.scroll) < 0.25f)
        M.scroll = M.scroll_to;
    menu_cols(mv, cx0, cx1, V_TOP - M.scroll, 1, &st, &sb);

    if (h > vh) {
        /* The edges fade where there is more, and a thumb shows where. */
        float t0 = V_TOP + vh * (M.scroll / h), t1 = V_TOP + vh * ((M.scroll + vh) / h);
        if (M.scroll > 0.5f) {
            fill_box(2, cx0 - 12.0f, V_TOP - 16.0f, cx1 + 12.0f, V_TOP, 0.0f, C_PANEL, 1.0f);
            M.q[2][M.nq[2] - 1].shape[3] = 28.0f * M.s;
        }
        if (M.scroll < h - vh - 0.5f) {
            fill_box(2, cx0 - 12.0f, V_BOT, cx1 + 12.0f, V_BOT + 16.0f, 0.0f, C_PANEL, 1.0f);
            M.q[2][M.nq[2] - 1].shape[3] = 28.0f * M.s;
        }
        /* The scroll bar, right of the cards (wide enough to be grabbed):
         * a dark track the height of the scrolled area and a thumb on it,
         * the page's share of what scrolls and where it is, at least SB_MIN
         * tall, with three grip lines across it. Lit where the pointer is
         * on it, cyan while held. The pointer finds the track and the thumb
         * (vr_core.c menu_ptr_update takes them), a little wider than
         * drawn. */
        float bx0 = SB_X1 - SB_W, bx1 = SB_X1, th = t1 - t0, c, lo, hi;
        int over = 0, held = mv->scroll_set >= 0.0f, k;
        uint32_t fill = C_DIM;
        if (th < SB_MIN)
            th = SB_MIN;
        lo = V_TOP + th * 0.5f;
        hi = V_BOT - th * 0.5f;
        c = lo + (hi - lo) * (M.scroll / (h - vh));
        t0 = c - th * 0.5f;
        t1 = c + th * 0.5f;
        if (mv->ptr_on && mv->ptr_x >= bx0 - 12.0f && mv->ptr_x <= bx1 + 8.0f &&
            mv->ptr_y >= V_TOP && mv->ptr_y <= V_BOT)
            over = 1;
        fill_box(2, bx0, V_TOP, bx1, V_BOT, SB_W * 0.5f, C_WELL, 1.0f);
        ring(2, bx0, V_TOP, bx1, V_BOT, SB_W * 0.5f, C_PANEL_ED, 1.5f);
        if (held)
            fill = C_CYAN;
        else if (over)
            fill = C_TEXT2;
        box(2, bx0 + 2.0f, t0, bx1 - 2.0f, t1, SB_W * 0.5f - 2.0f, fill, 1.0f,
            C_CYAN, over && !held ? 1.0f : 0.0f, 2.0f, 1.0f);
        for (k = -1; k <= 1; k++)
            fill_box(2, bx0 + 8.0f, c + 7.0f * (float)k - 1.25f, bx1 - 8.0f,
                     c + 7.0f * (float)k + 1.25f, 1.25f, held ? C_CYAN_TXT : C_PANEL, 0.85f);
        hit_add(VR_HIT_SCROLL, -1, 0, bx0 - 12.0f, V_TOP, bx1 + 8.0f, V_BOT, lo, hi, 0);
        hit_add(VR_HIT_THUMB, -1, 0, bx0 - 12.0f, t0 - 6.0f, bx1 + 8.0f, t1 + 6.0f, lo, hi, 0);
        if (g_hit_on && g_nhit_next > 0 && g_hit_next[g_nhit_next - 1].h.kind == VR_HIT_THUMB)
            g_hit_next[g_nhit_next - 1].h.mid = c;
    }
    if (mv->hold > 0.0f) {
        fill_box(2, cx0, 630.0f, cx1, 638.0f, 4.0f, C_WELL, 1.0f);
        fill_box(2, cx0, 630.0f, cx0 + (cx1 - cx0) * mv->hold, 638.0f, 4.0f, C_CYAN, 1.0f);
    }
    menu_hints(2, mv, cx0, 674.0f);
    /* What this build is, at the right of the foot (vr_core.c build_line). */
    if (mv->build[0])
        text_right(2, F_HINT, AB_X1, 674.0f, C_DIM, mv->build);
    if (mv->ptr_on) {
        /* The pointer's dot, as on the title's menus: white, a dark ring. */
        float px = mv->ptr_x, py = mv->ptr_y;
        box(2, px - 9.0f, py - 9.0f, px + 9.0f, py + 9.0f, 9.0f, 0xFFFFFF, 0.95f, 0x000000, 0.6f,
            2.5f, 1.0f);
    }
    memcpy(g_hit, g_hit_next, (size_t)g_nhit_next * sizeof g_hit[0]);
    g_nhit = g_nhit_next;
    g_hit_on = 0;
}

static void menu_draw_layer(int layer, unsigned w, unsigned h, int clip_x0, int clip_y0, int clip_x1,
                            int clip_y1)
{
    int at;

    for (at = 0; at < M.nq[layer]; at += MQ_MAX) {
        int n = M.nq[layer] - at < MQ_MAX ? M.nq[layer] - at : MQ_MAX;
        MenuConstants *c = (MenuConstants *)rhi_buffer_map(M.cb, RHI_MAP_WRITE_DISCARD);
        if (!c)
            return;
        c->info[0] = (float)M.font.w;
        c->info[1] = (float)M.font.h;
        c->info[2] = (float)w;
        c->info[3] = (float)h;
        memcpy(c->q, &M.q[layer][at], (size_t)n * sizeof(MenuQuad));
        rhi_buffer_unmap(M.cb);
        if (clip_x1 > clip_x0) {
            RhiRect r;
            r.left = clip_x0; r.top = clip_y0; r.right = clip_x1; r.bottom = clip_y1;
            rhi_set_raster_state(M.clip);
            rhi_set_scissor(&r);
        } else
            rhi_set_raster_state(g.raster);
        rhi_draw((uint32_t)n * 6u, 0);
    }
}

void vr_draw_menu(RhiView *dst, unsigned w, unsigned h, const VrMenuView *mv)
{
    static const float clear[4] = { 0, 0, 0, 0 };
    RhiOutputState saved;
    RhiViewport vp;
    float bf[4] = { 1, 1, 1, 1 };
    float cx0;

    /* The faces are made for the image's height (VR_MENU_H design units
     * tall), as the wheel's square images are: the same atlas for both. */
    if (!dst || !mv || !w || !h || !menu_create(h))
        return;
    menu_layout(mv);
    cx0 = mv->ntabs > 0 ? rail_x1(mv) + 24.0f : P_X0 + 24.0f;

    rhi_output_save(&saved);
    rhi_clear_color(dst, clear);
    vp.x = vp.y = 0.0f;
    vp.width = (float)w;
    vp.height = (float)h;
    vp.min_depth = 0.0f;
    vp.max_depth = 1.0f;
    rhi_set_render_target(dst, NULL);
    rhi_set_viewports(1, &vp);
    rhi_set_vertex_layout(NULL);
    rhi_set_topology(RHI_TOPOLOGY_TRIANGLES);
    rhi_set_shader(RHI_STAGE_VERTEX, M.vs);
    rhi_set_shader(RHI_STAGE_PIXEL, M.ps);
    rhi_set_uniform_buffers(RHI_STAGE_VERTEX, 7, 1, &M.cb);
    rhi_set_uniform_buffers(RHI_STAGE_PIXEL, 7, 1, &M.cb);
    rhi_set_textures(8, 1, &M.srv);
    rhi_set_samplers(8, 1, &g.linear);
    rhi_set_blend_state(g.premul, bf, 0xFFFFFFFF);
    rhi_set_depth_state(g.depth, 0);
    menu_draw_layer(0, w, h, 0, 0, 0, 0);
    menu_draw_layer(3, w, h, (int)(P_X0 * M.s), (int)(RV_TOP * M.s),
                    (int)((cx0 - 24.0f) * M.s), (int)(RV_BOT * M.s + 0.5f));
    menu_draw_layer(1, w, h, (int)((cx0 - 16.0f) * M.s), (int)(V_TOP * M.s),
                    (int)((AB_X0 - 8.0f) * M.s), (int)(V_BOT * M.s + 0.5f));
    menu_draw_layer(2, w, h, 0, 0, 0, 0);
    {
        RhiRect r;
        RhiView *none = NULL;
        r.left = r.top = 0;
        r.right = (int)w;
        r.bottom = (int)h;
        rhi_set_scissor(&r);
        rhi_set_raster_state(g.raster);
        rhi_set_textures(8, 1, &none);
    }
    rhi_output_restore(&saved);
}

/* A weapon's name in one line, or two split at the space nearest the
 * middle that lets both fit `w` (the hand wheel's labels). */
static int name_lines(const char *name, int f, float w, char a[24], char b[24])
{
    int n = (int)strlen(name), best = -1, i;
    float bestd = 1e9f;

    snprintf(a, 24, "%s", name);
    b[0] = 0;
    if (text_w(f, name, 0.0f) <= w)
        return 1;
    for (i = 1; i < n - 1; i++) {
        char l[24], r[24];
        float d;
        if (name[i] != ' ' || i >= 23 || n - i - 1 >= 24)
            continue;
        memcpy(l, name, (size_t)i);
        l[i] = 0;
        snprintf(r, sizeof r, "%s", name + i + 1);
        d = fabsf((float)i - (float)n * 0.5f);
        if (text_w(f, l, 0.0f) <= w && text_w(f, r, 0.0f) <= w && d < bestd) {
            bestd = d;
            best = i;
        }
    }
    if (best < 0)
        return 1;
    memcpy(a, name, (size_t)best);
    a[best] = 0;
    snprintf(b, 24, "%s", name + best + 1);
    return 2;
}

/* ── the hand wheel ─────────────────────────────────────────────────────
 *
 * As in Half-Life: Alyx and the HL2 VR mod (vr_core.c ring_open): a ring
 * of wedges round a middle, clockwise from the top, the title's weapons in
 * its own order, eight more round those when there are more. The wedge
 * the hand is in is lifted outwards and ringed in cyan; the one held is a
 * little lighter, marked HOLDING; one with no ammo is dimmed. The middle
 * says what letting go does. Its radii are the reach vr_core.c picks by
 * (RING_MIDDLE_M, RING_OUTER_M over VR_RING_PANEL_M). */
#define RING_C       360.0f             /* its middle, design units */
#define RING_MID_R   74.0f              /* the middle's disc */
#define RING_IN0     84.0f              /* the inner ring */
#define RING_IN1     250.0f             /* ... alone */
#define RING_IN1_TWO 214.0f             /* ... with an outer ring */
#define RING_OUT0    220.0f
#define RING_OUT1    338.0f
#define RING_GAP_DEG 1.4f

static void ring_label(float cx, float cy, float w, const XboxVrWheelItem *it, int picked, int held)
{
    const int L = 2;
    char name[24], a[24], b[24], ammo[24];
    int lines, f = F_LABEL, pair = 0;
    float y;
    size_t n;
    uint32_t col = it->ammo == 0 ? C_DIM : picked ? C_TEXT : C_TEXT2;

    snprintf(name, sizeof name, "%s", it->name);
    n = strlen(name);
    if (n > 5 && !strcmp(name + n - 5, " (x2)")) {
        name[n - 5] = 0;
        pair = 1;
    }
    lines = name_lines(name, f, w, a, b);
    if (text_w(f, a, 0.0f) > w || text_w(f, b, 0.0f) > w) {
        f = F_OPT;
        lines = name_lines(name, f, w, a, b);
    }
    ammo[0] = 0;
    if (it->ammo >= 0)
        snprintf(ammo, sizeof ammo, pair ? "x2 \xB7 %d" : "%d", it->ammo);
    else if (pair)
        snprintf(ammo, sizeof ammo, "x2");
    y = cy - (lines == 2 ? 11.0f : 0.0f) - (ammo[0] ? 9.0f : 0.0f) - (held ? 8.0f : 0.0f);
    text_centre(L, f, cx, mid(f, y), col, a);
    if (lines == 2) {
        y += 21.0f;
        text_centre(L, f, cx, mid(f, y), col, b);
    }
    if (ammo[0]) {
        y += 20.0f;
        text_centre(L, F_OPT, cx, mid(F_OPT, y), it->ammo == 0 ? C_DIM : C_VALUE, ammo);
    }
    if (held)
        text_centre(L, F_SECTION, cx, mid(F_SECTION, y + 18.0f), C_DIM, "HOLDING");
}

static void ring_layout(const VrWheelView *wv)
{
    const int L = 2;
    const float half = 22.5f - RING_GAP_DEG;
    int k, sel = wv->ring_sel;

    M.nq[0] = M.nq[1] = M.nq[2] = M.nq[3] = 0;
    /* The wedges, the one picked last (over its neighbours). */
    for (k = 0; k < VR_RING_SLOTS; k++) {
        int it = wv->ring_item[k], outer = k >= 8;
        float r0 = outer ? RING_OUT0 : RING_IN0;
        float r1 = outer ? RING_OUT1 : (wv->ring_outer ? RING_IN1_TWO : RING_IN1);
        float md = (float)(k % 8) * 45.0f;
        if (k == sel || it < 0 || it >= wv->nitems)
            continue;
        wedge(L, RING_C, RING_C, r0 - 1.0f, r1 + 1.0f, md, half + 0.3f, C_CARD_ED, 1.0f);
        wedge(L, RING_C, RING_C, r0, r1, md, half, k == wv->ring_held ? C_FOCUS : C_CARD, 0.95f);
    }
    if (sel >= 0 && sel < VR_RING_SLOTS && wv->ring_item[sel] >= 0 && wv->ring_item[sel] < wv->nitems) {
        int outer = sel >= 8;
        float r0 = outer ? RING_OUT0 : RING_IN0;
        float r1 = outer ? RING_OUT1 : (wv->ring_outer ? RING_IN1_TWO : RING_IN1);
        float md = (float)(sel % 8) * 45.0f, lift = outer ? 6.0f : 10.0f;
        float dx = lift * sinf(md * (float)M_PI / 180.0f), dy = -lift * cosf(md * (float)M_PI / 180.0f);
        wedge(L, RING_C + dx, RING_C + dy, r0 - 3.0f, r1 + 3.0f, md, half + 1.0f, C_CYAN, 1.0f);
        wedge(L, RING_C + dx, RING_C + dy, r0, r1, md, half, C_FOCUS, 1.0f);
    }
    /* Their names and ammo, along each wedge's middle. */
    for (k = 0; k < VR_RING_SLOTS; k++) {
        int it = wv->ring_item[k], outer = k >= 8;
        float r0 = outer ? RING_OUT0 : RING_IN0;
        float r1 = outer ? RING_OUT1 : (wv->ring_outer ? RING_IN1_TWO : RING_IN1);
        float md = (float)(k % 8) * 45.0f, rm = (r0 + r1) * 0.5f + (k == sel ? (outer ? 6.0f : 10.0f) : 0.0f);
        float w = 2.0f * rm * sinf(22.5f * (float)M_PI / 180.0f) * 0.86f;
        if (it < 0 || it >= wv->nitems)
            continue;
        if (w > r1 - r0 + 40.0f)
            w = r1 - r0 + 40.0f;
        ring_label(RING_C + rm * sinf(md * (float)M_PI / 180.0f), RING_C - rm * cosf(md * (float)M_PI / 180.0f),
                   w, &wv->items[it], k == sel, k == wv->ring_held);
    }
    /* The middle. */
    box(L, RING_C - RING_MID_R, RING_C - RING_MID_R, RING_C + RING_MID_R, RING_C + RING_MID_R, RING_MID_R,
        C_WELL, 0.96f, C_PANEL_ED, 1.0f, 1.0f, 1.0f);
    if (sel >= 0) {
        const char *t = "LET GO TO TAKE";
        float tw = text_w(F_HINT_B, t, 0.5f) + 14.0f;
        fill_box(L, RING_C - tw * 0.5f, RING_C - 20.0f, RING_C + tw * 0.5f, RING_C + 2.0f, 5.0f, C_CYAN, 1.0f);
        text_centre(L, F_HINT_B, RING_C, mid(F_HINT_B, RING_C - 9.0f), C_CYAN_TXT, t);
        text_centre(L, F_HINT, RING_C, mid(F_HINT, RING_C + 20.0f), C_DIM, "back here: no change");
    } else {
        text_centre(L, F_LABEL, RING_C, mid(F_LABEL, RING_C - 10.0f), C_TEXT2, "Reach to pick");
        text_centre(L, F_HINT, RING_C, mid(F_HINT, RING_C + 14.0f), C_DIM, "let go here: no change");
    }
}

/* Layer 2's quads onto a w x h image: the wheel's, the screen's button. */
static void panel_draw(RhiView *dst, unsigned w, unsigned h)
{
    static const float clear[4] = { 0, 0, 0, 0 };
    RhiOutputState saved;
    RhiViewport vp;
    float bf[4] = { 1, 1, 1, 1 };

    rhi_output_save(&saved);
    rhi_clear_color(dst, clear);
    vp.x = vp.y = 0.0f;
    vp.width = (float)w;
    vp.height = (float)h;
    vp.min_depth = 0.0f;
    vp.max_depth = 1.0f;
    rhi_set_render_target(dst, NULL);
    rhi_set_viewports(1, &vp);
    rhi_set_vertex_layout(NULL);
    rhi_set_topology(RHI_TOPOLOGY_TRIANGLES);
    rhi_set_shader(RHI_STAGE_VERTEX, M.vs);
    rhi_set_shader(RHI_STAGE_PIXEL, M.ps);
    rhi_set_uniform_buffers(RHI_STAGE_VERTEX, 7, 1, &M.cb);
    rhi_set_uniform_buffers(RHI_STAGE_PIXEL, 7, 1, &M.cb);
    rhi_set_textures(8, 1, &M.srv);
    rhi_set_samplers(8, 1, &g.linear);
    rhi_set_blend_state(g.premul, bf, 0xFFFFFFFF);
    rhi_set_depth_state(g.depth, 0);
    menu_draw_layer(2, w, h, 0, 0, 0, 0);
    {
        RhiView *none = NULL;
        rhi_set_raster_state(g.raster);
        rhi_set_textures(8, 1, &none);
    }
    rhi_output_restore(&saved);
}

static void vr_draw_ring(RhiView *dst, unsigned size, const VrWheelView *wv)
{
    if (!dst || !wv || !size || !menu_create(size))
        return;
    ring_layout(wv);
    panel_draw(dst, size, size);
}

/* ── the VR menu's button beside the virtual screen ──
 *
 * A card in the menu's look, the image's size in design units at the
 * menu's scale: VR MENU, and under it how else to open it; lit (cyan edge,
 * the focus wash) it says what the trigger does. */
void vr_draw_screen_button(RhiView *dst, unsigned w, unsigned h, unsigned size, int lit)
{
    const int L = 2;
    float dw, dh;

    if (!dst || !w || !h || !size || !menu_create(size))
        return;
    dw = (float)w / M.s;
    dh = (float)h / M.s;
    M.nq[0] = M.nq[1] = M.nq[2] = M.nq[3] = 0;
    box(L, 6.0f, 6.0f, dw - 6.0f, dh - 6.0f, 24.0f, lit ? C_FOCUS : C_PANEL, 0.94f,
        lit ? C_CYAN : C_PANEL_ED, 1.0f, lit ? 3.5f : 2.0f, 1.0f);
    text_centre(L, F_TITLE, dw * 0.5f, mid(F_TITLE, dh * 0.40f), C_TEXT, "VR MENU");
    text_centre(L, F_LABEL, dw * 0.5f, mid(F_LABEL, dh * 0.72f), lit ? C_VALUE : C_DIM,
                lit ? "pull the trigger" : "or click both sticks");
    panel_draw(dst, w, h);
}

/* ── a preview, without a headset ── */

static void write_bmp(const char *path, const uint8_t *rgba, unsigned w, unsigned h)
{
    FILE *f = fopen(path, "wb");
    uint8_t hd[54];
    unsigned row = w * 3, pad = (4 - row % 4) % 4, size = (row + pad) * h, x, y;

    if (!f)
        return;
    memset(hd, 0, sizeof hd);
    hd[0] = 'B'; hd[1] = 'M';
    hd[2] = (uint8_t)(54 + size); hd[3] = (uint8_t)((54 + size) >> 8);
    hd[4] = (uint8_t)((54 + size) >> 16); hd[5] = (uint8_t)((54 + size) >> 24);
    hd[10] = 54; hd[14] = 40;
    hd[18] = (uint8_t)w; hd[19] = (uint8_t)(w >> 8);
    hd[22] = (uint8_t)h; hd[23] = (uint8_t)(h >> 8);
    hd[26] = 1; hd[28] = 24;
    fwrite(hd, 1, sizeof hd, f);
    for (y = h; y-- > 0;) {
        static const uint8_t zero[4] = { 0, 0, 0, 0 };
        for (x = 0; x < w; x++) {
            /* Over the dark the design was drawn on (premultiplied). */
            const uint8_t *p = rgba + ((size_t)y * w + x) * 4;
            static const uint8_t bg[3] = { 0x06, 0x08, 0x0B };
            uint8_t o[3];
            int k;
            for (k = 0; k < 3; k++)
                o[k] = (uint8_t)(p[k] + bg[k] * (255 - p[3]) / 255);
            fputc(o[2], f); fputc(o[1], f); fputc(o[0], f);
        }
        fwrite(zero, 1, pad, f);
    }
    fclose(f);
}

void vr_draw_menu_preview(void)
{
    static int frames, done;
    const char *dir = getenv("RECOMP_VR_MENU_PREVIEW");
    const unsigned size = 1024, mw = 2048, mh = 1024;  /* the wheel's square, the menu's 2:1 */
    RhiImageDesc td;
    RhiImage *img, *mimg;
    RhiView *rtv, *mrtv;
    uint8_t *px, *mpx;
    int page;

    if (done || !dir || !*dir || ++frames < 300)
        return;
    done = 1;
    if (!rhi_device_ready())
        return;
    memset(&td, 0, sizeof td);
    td.type = RHI_IMAGE_2D;
    td.width = td.height = size;
    td.depth = 1;
    td.mip_levels = 1;
    td.format = RHI_FORMAT_R8G8B8A8_UNORM;
    td.samples = 1;
    td.usage = RHI_USAGE_DEFAULT;
    td.bind = RHI_BIND_RENDER_TARGET | RHI_BIND_SAMPLED;
    if (!(img = rhi_image_create(&td, NULL)) || !(rtv = rhi_view_create(img, RHI_VIEW_RENDER_TARGET, NULL)) ||
        !(px = (uint8_t *)malloc((size_t)size * size * 4))) {
        fprintf(stderr, "[VR] menu preview: no image\n");
        return;
    }
    td.width = mw;
    td.height = mh;
    if (!(mimg = rhi_image_create(&td, NULL)) || !(mrtv = rhi_view_create(mimg, RHI_VIEW_RENDER_TARGET, NULL)) ||
        !(mpx = (uint8_t *)malloc((size_t)mw * mh * 4))) {
        fprintf(stderr, "[VR] menu preview: no image for the menu\n");
        return;
    }
    for (page = 0; page < 16; page++) {
        static const int sels[5] = { -1, 1, 1000, 0, 1000 };
        int v;
        for (v = 0; v < 5; v++) {
            VrMenuView mv;
            char path[512];
            int k, sel = sels[v];
            if (!vr_core_menu_preview_view(&mv, page, 0))
                break;
            if (sel == 1000)
                sel = mv.n - 2;                     /* the last row: the page scrolled */
            vr_core_menu_preview_view(&mv, page, sel);
            if (v == 1) {
                /* The pointer's dot, and what it would find there
                 * (RECOMP_VR_MENU_PREVIEW_DOT=<x>,<y>[,held] puts it
                 * somewhere else, in the panel's design units; `held` draws
                 * a step button under it as a trigger holds it). */
                const char *dot = getenv("RECOMP_VR_MENU_PREVIEW_DOT");
                mv.ptr_on = 1;
                mv.ptr_x = 420.0f;
                mv.ptr_y = 190.0f;
                if (dot && sscanf(dot, "%f,%f", &mv.ptr_x, &mv.ptr_y) == 2 && strstr(dot, "held")) {
                    VrMenuHit at;
                    for (k = 0; k < 40; k++)
                        vr_draw_menu(mrtv, mw, mh, &mv);
                    if (vr_draw_menu_hit(mv.ptr_x, mv.ptr_y, &at) && at.kind == VR_HIT_STEP) {
                        mv.step_row = at.row;
                        mv.step_arg = at.arg;
                    }
                }
            }
            if (v == 4) {
                /* The scroll bar held halfway, the dot on it. */
                mv.ptr_on = 1;
                mv.ptr_x = SB_X1 - SB_W * 0.5f;
                mv.ptr_y = 372.0f;
                mv.scroll_set = 0.5f;
            }
            for (k = 0; k < 40; k++)                /* let the scroll settle */
                vr_draw_menu(mrtv, mw, mh, &mv);
            if (v == 1 || v == 4) {
                int h;
                VrMenuHit at;
                vr_draw_menu_hit(mv.ptr_x, mv.ptr_y, &at);
                fprintf(stderr, "[VR] menu preview: page %d, the dot on kind %d row %d arg %d; "
                        "%d places:", page, at.kind, at.row, at.arg, g_nhit);
                for (h = 0; h < g_nhit; h++)
                    fprintf(stderr, " %d/%d/%d@%.0f,%.0f-%.0f,%.0f", g_hit[h].h.kind, g_hit[h].h.row,
                            g_hit[h].h.arg, g_hit[h].r[0], g_hit[h].r[1], g_hit[h].r[2], g_hit[h].r[3]);
                fprintf(stderr, "\n");
            }
            if (rhi_image_readback(mimg, 0, mpx, mw * 4) != 0) {
                fprintf(stderr, "[VR] menu preview: readback failed\n");
                continue;
            }
            snprintf(path, sizeof path, "%s/menu_%d_%c.bmp", dir, page, "rflpg"[v]);
            write_bmp(path, mpx, mw, mh);
            fprintf(stderr, "[VR] menu preview: %s\n", path);
        }
    }
    {
        /* The rail of pages with more tabs than fit: as the menu shows it
         * with its own scroll bar, on the last tab (scrolled to it), then
         * the bar held at the top with the dot on it. */
        VrMenuView mv;
        char path[512];
        int v, k;
        for (v = 0; v < 2 && vr_core_menu_preview_view(&mv, 0, 0); v++) {
            while (mv.ntabs < 15) {
                snprintf(mv.tabs[mv.ntabs], sizeof mv.tabs[0], "More %d", mv.ntabs + 1);
                mv.ntabs++;
            }
            mv.tab = v ? 0 : mv.ntabs - 1;
            if (v) {
                mv.ptr_on = 1;
                mv.ptr_x = TAB_X1 + 2.0f + SB_W * 0.5f;
                mv.ptr_y = 110.0f;
                mv.tab_scroll_set = 0.0f;
            }
            for (k = 0; k < 40; k++)
                vr_draw_menu(mrtv, mw, mh, &mv);
            if (v) {
                VrMenuHit at;
                vr_draw_menu_hit(mv.ptr_x, mv.ptr_y, &at);
                fprintf(stderr, "[VR] menu preview: the rail's bar: the dot on kind %d\n", at.kind);
            }
            if (rhi_image_readback(mimg, 0, mpx, mw * 4) == 0) {
                snprintf(path, sizeof path, "%s/menu_rail_%c.bmp", dir, "eh"[v]);
                write_bmp(path, mpx, mw, mh);
                fprintf(stderr, "[VR] menu preview: %s\n", path);
            }
        }
    }
    {
        /* The hand wheel: eight weapons (Unarmed at the bottom, the S47
         * held, the Shotgun picked, the sniper rifle empty), then twelve
         * (an outer ring, its first picked), then none picked. */
        static const XboxVrWheelItem items[12] = {
            { 8, 0, 30, "Soviet S47" }, { 24, 0, 6, "Shotgun" }, { 11, 0, 1, "Rocket Launcher" },
            { 19, 0, 3, "Proximity Mine" }, { 45, 0, -1, "Unarmed" }, { 35, 0, -1, "Temporal Uplink" },
            { 2, 0, 8, "Luger Pistol" }, { 6, 0, 0, "Sniper Rifle" }, { 16, 0, 40, "SBP90 Machinegun (x2)" },
            { 22, 0, 2, "TNT" }, { 5, 0, 200, "Minigun" }, { 12, 0, 12, "Sci-Fi Handgun" },
        };
        VrWheelView wv;
        char path[512];
        int v, k;
        for (v = 0; v < 3; v++) {
            memset(&wv, 0, sizeof wv);
            wv.open = wv.ring = 1;
            wv.items = items;
            wv.nitems = v == 1 ? 12 : 8;
            for (k = 0; k < VR_RING_SLOTS; k++)
                wv.ring_item[k] = k < wv.nitems ? k : -1;
            wv.ring_outer = wv.nitems > 8;
            wv.ring_held = 0;
            wv.ring_sel = v == 0 ? 1 : v == 1 ? 8 : -1;
            for (k = 0; k < 2; k++)
                vr_draw_ring(rtv, size, &wv);
            if (rhi_image_readback(img, 0, px, size * 4) == 0) {
                snprintf(path, sizeof path, "%s/ring_%d.bmp", dir, v);
                write_bmp(path, px, size, size);
                fprintf(stderr, "[VR] menu preview: %s\n", path);
            }
        }
    }
    free(px);
    free(mpx);
    rhi_view_destroy(rtv);
    rhi_image_destroy(img);
    rhi_view_destroy(mrtv);
    rhi_image_destroy(mimg);
}
