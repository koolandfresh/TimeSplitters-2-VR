/*
 * d3d8_lights.c -- a title's lights drawn by the renderer: soft glows, and
 * the pools of light they throw on what is around them.
 *
 * xbox_D3D8DrawGlows (src/hle/hle_d3d8_glows.c) hands over each light as a
 * point in the world, a radius and a colour. Drawn here, in one pass per
 * kind, with the device's depth as a shader input:
 *
 *   pools  around each light, every pixel of the scene within its range is
 *          lit: its point in the world is worked back from the depth, its
 *          facing from how that point changes across the screen, and the
 *          light is screened onto the picture there (dst + light
 *          (1 - dst): dark surfaces lit, bright ones never past white),
 *          falling off to nothing at the edge of the range. No
 *          shadows: the range is kept short.
 *   glows  a disc facing the camera at each light, bright in the middle;
 *          where the scene behind it is near, it fades out by how near
 *          ("soft particles"), so a glow beside a wall or a ceiling fades
 *          into it instead of being cut off straight along it.
 *
 * Every pixel is worked through each eye's own matrix: in a headset's single
 * pass (d3d8_vr_eyes.h) the scene and its depth are two layers drawn with
 * multiview, and the eye's matrix is the title's view and projection
 * carried into that eye (vr_core_eye_clip), as the world's own draws are.
 * Without a headset there is one view, the title's.
 *
 * Depth is a shader input here, so the pass draws with no depth target: the
 * output state is saved and put back, and the device binds its own shaders
 * and states again at its next draw.
 *
 * Late (RECOMP_D3D8_LIGHTS_LATE=1, vr_lights_late, the default in VR;
 * xbox_D3D8SetLightsLate for an A/B): the pass is queued where the title asks for it and drawn as
 * late as the frame allows -- at its present, or before something that must
 * not be lit or must see the lights (d3d8_lights_flush's callers: 2D placed
 * as HUD or testing no depth, a screen copy, a clear or a change of target,
 * the screen's inset). Drawn where it is asked for, it splits a tiler's
 * frame in three: the scene, the lights (colour only), then the rest with
 * colour and depth loaded back in, and the depth stored again at the end.
 * Late it is two, with nothing loaded back. What the title draws between
 * its lights and its HUD (snow, mist, its own gun) is under them now; the
 * gun and the HUD are nearer than the world's near plane, and depths there
 * are left alone (c.ao[3]).
 *
 * Half resolution (vr_lights_half, the GRAPHICS page's HALF-RES LIGHTS; on
 * by default since it was checked in a headset). The pools, their shadows
 * and the ambient occlusion are most of what the pass costs, and every
 * pixel of both eyes pays for them.
 * With it on they are worked out for a quarter of the pixels, into images
 * of half the scene's width and height, both eyes at once where the scene
 * is layered, foveated or not (half_draw says why):
 *
 *   1. the depth, halved: each half pixel takes the farthest of the four
 *      depths it covers, so a half pixel on the edge of the gun or of the
 *      HUD is the world's behind it, not theirs;
 *   2. the light: alpha is the ambient occlusion's share, colour what the
 *      pools leave of the picture's dark -- each pool multiplies it by
 *      (1 - its light), which is what screening them on one after another
 *      comes to. The same shaders as the whole pass, given the halved depth
 *      and the half size;
 *   3. onto the scene, in the pass the glows are drawn in, with two draws
 *      of one filtered read each: the picture times (occlusion x colour),
 *      then plus (1 - colour). That is the whole pass's result exactly:
 *      1 - (1 - picture x occlusion) x product(1 - light). On an edge the
 *      read takes only the half pixels of the pixel's own surface, by
 *      step 1's depth (light_px), or none (else white specks).
 *
 * The glows stay at the whole size (a read each, and they are what is
 * looked at) -- unless the governor has taken everything else out and the
 * GPU still cannot hold the frames (xbox_vr_glows_half; Siberia's
 * floodlights: up to 7.7 ms of the GPU a title frame in their glows
 * alone). Then they are drawn at step 2 too, into an image of their
 * own against the halved depth, and added onto the scene at step 3 with
 * one filtered read (RECOMP_D3D8_GLOWS_HALF=0/1 overrides, for an A/B).
 * What is nearer than the world's near plane is left alone
 * at step 3 as before, pixel by pixel. If the half pass's shaders or
 * images cannot be made the whole pass is drawn, and the log says so.
 *
 * How much of an eye's picture the glows' squares cover is said every 300
 * passes ("[D3D8] lights: glows ..."): what the glows cost follows it.
 */
#include "d3d8_internal.h"
#include "recomp_config.h"   /* RECOMP_D3D8_LIGHTS_LATE */
#include "vr/vr_engine.h"
#include "vr/vr_quest_pacing.h"
#include "xbox_vr.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_LIGHTS 64

typedef struct {
    float eye_m[8][4];          /* each eye's clip = M p: rows, the left eye's first */
    float eye_inv[8][4];        /* and M's inverse */
    float eye_z[2][4];          /* z = a w + b: a, b; title units to w; [0][3]: research,
                                 * what late leaves alone shown magenta */
    float eye_pos[2][4];        /* where each eye is, in the world */
    float screen[4];            /* width, height, 1/width, 1/height */
    float cam_r[4], cam_u[4];   /* the camera's right and up */
    float counts[4];            /* lights, pool range (x radius), pool strength, pool range at most */
    float opts[4];              /* shadows on, their steps, an occluder's thickness, the start's bias */
    float ao[4];                /* ambient occlusion: strength, radius, samples; late, the
                                 * depth under which a pixel is not the world's (0: none) */
    float fov[4];               /* where the costly parts are done: ambient occlusion whole within
                                 * x of the picture's middle (1 its edge) and gone y further out,
                                 * gone from z units away, fading over the w before; shadows within
                                 * x + y */
    float a[MAX_LIGHTS][4];     /* position, radius */
    float b[MAX_LIGHTS][4];     /* colour, how much of its glow */
    float c[MAX_LIGHTS][4];     /* its pool's range (0 the default), its pool's gain */
    float half_k[2][4];         /* half resolution. [0]: a scene pixel to the light image's uv (x, y),
                                 * the last uv read (z, w). [1]: the eye a half pass draws (x), the
                                 * scene's last pixel (z, w) */
} LightConstants;

static const char kSource[] =
    "cbuffer Lights : register(b7) {\n"
    "    float4 eyeM[8];\n"
    "    float4 eyeInv[8];\n"
    "    float4 eyeZ[2];\n"
    "    float4 eyePos[2];\n"
    "    float4 screen;\n"
    "    float4 camR;\n"
    "    float4 camU;\n"
    "    float4 counts;\n"
    "    float4 opts;\n"
    "    float4 ao;\n"
    "    float4 fov;\n"
    "    float4 lightA[64];\n"
    "    float4 lightB[64];\n"
    "    float4 lightC[64];\n"
    "    float4 halfK[2];\n"
    "};\n"
    /* A light's pool: its own range, or the glow's radius times the pass's
     * range at most the pass's most; its own gain times the pass's. */
    "float pool_range(uint g) {\n"
    "    return lightC[g].x > 0.0 ? lightC[g].x : min(lightA[g].w * counts.y, counts.w);\n"
    "}\n"
    "#ifdef __spirv__\n"
    "Texture2DArray<float> depthTex : register(t9);\n"
    "float scene_depth(float2 px, uint view) { return depthTex.Load(int4(int2(px), (int)view, 0)); }\n"
    "#define VIEW_IN , uint vrView : SV_ViewID\n"
    "#define VIEW_OF vrView\n"
    "#else\n"
    "Texture2D<float> depthTex : register(t9);\n"
    "float scene_depth(float2 px, uint view) { return depthTex.Load(int3(int2(px), 0)); }\n"
    "#define VIEW_IN\n"
    "#define VIEW_OF 0u\n"
    "#endif\n"
    "static const float2 kCorner[6] = { float2(-1, -1), float2(1, -1), float2(1, 1),\n"
    "                                   float2(-1, -1), float2(1, 1), float2(-1, 1) };\n"
    "float4 to_clip(float3 p, uint e) {\n"
    "    uint b = e * 4u;\n"
    "    float4 q = float4(p, 1);\n"
    "    return float4(dot(eyeM[b], q), dot(eyeM[b + 1u], q), dot(eyeM[b + 2u], q), dot(eyeM[b + 3u], q));\n"
    "}\n"
    /* The scene's w at a pixel, from its depth (z = a w + b, so z/w = a + b/w);
     * very large where nothing was drawn (the far plane, the sky). Late, the
     * same for what is nearer than the world's near plane (the gun, the HUD):
     * nothing is lit there and nothing there shades the world. One return:
     * FXC failed with an internal error on an early one in the pools. */
    "float scene_w(float d, uint e) {\n"
    "    float den = d - eyeZ[e].x;\n"
    "    float w = abs(den) < 1e-9 ? 1e30 : eyeZ[e].y / den;\n"
    "    return w > 0.0 && d >= ao.w ? w : 1e30;\n"
    "}\n"
    /* How far from the middle of the eye's picture a pixel is (1 at an
     * edge's middle), and a number that differs from pixel to pixel. */
    "float from_middle(float2 px) { return length(px * screen.zw * 2.0 - 1.0); }\n"
    "float pixel_noise(float2 px) { return frac(52.9829189 * frac(dot(px, float2(0.06711056, 0.00583715)))); }\n"
    "struct GOut {\n"
    "    float4 pos : SV_Position;\n"
    "    float2 uv : TEXCOORD0;\n"
    "    nointerpolation float4 rgbs : TEXCOORD1;\n"     /* colour, the soft range in w */
    "    float w : TEXCOORD2;\n"
    "    nointerpolation uint eye : TEXCOORD3;\n"
    "    nointerpolation float near : TEXCOORD4;\n"   /* faded while the eye is inside it */
    "    nointerpolation float gain : TEXCOORD5;\n"   /* how much of its glow */
    "};\n"
    /* A corner of light g's disc in eye e (vs_glow, and vs_glow_half below). */
    "GOut glow_vert(uint id, uint e) {\n"
    "    GOut o;\n"
    "    uint g = id / 6u;\n"
    "    float2 c = kCorner[id % 6u];\n"
    "    float4 A = lightA[g];\n"
    "    float3 d = eyePos[e].xyz - A.xyz;\n"
    "    float dist = max(length(d), 1e-4);\n"
    /* In front of the lamp by half its radius (at most 0.3 of the way), so
     * the lamp's own shade does not fade its middle. */
    "    float3 p = A.xyz + d / dist * min(0.5 * A.w, 0.3 * dist) + (c.x * camR.xyz + c.y * camU.xyz) * A.w;\n"
    "    float4 clip = to_clip(p, e);\n"
    "    o.pos = clip;\n"
    "    o.uv = c;\n"
    "    o.rgbs = float4(lightB[g].rgb, 0.5 * A.w * eyeZ[e].z);\n"
    "    o.w = clip.w;\n"
    "    o.eye = e;\n"
    /* A big glow (a floodlight's) seen from inside it would cover the view:
     * gone at its middle, whole from twice its radius away. */
    "    o.near = saturate(dist / (2.0 * A.w));\n"
    /* And a big one a little dimmer: a quarter off from 2 units across to
     * 8 (Siberia's white floodlights, a little strong in the headset). */
    "    o.near *= lerp(1.0, 0.75, saturate((A.w - 2.0) / 6.0));\n"
    "    o.gain = lightB[g].w;\n"
    "    if (lightB[g].w <= 0.0) o.pos = float4(0, 0, 0, 0);\n"
    "    return o;\n"
    "}\n"
    "GOut vs_glow(uint id : SV_VertexID VIEW_IN) {\n"
    "    uint view = VIEW_OF;\n"
    "    GOut o = glow_vert(id, min(view, 1u));\n"
    "    if (view >= 2u) o.pos = float4(0, 0, 0, 0);\n"
    "    return o;\n"
    "}\n"
    "float4 ps_glow(GOut i) : SV_Target {\n"
    "    float r = length(i.uv), t = saturate(1.0 - r);\n"
    /* The square's corners, outside the disc: nothing of the glow there,
     * so no read of the depth and nothing blended (Siberia's floodlights,
     * 7.7 ms of the GPU a title frame in their glows). */
    "    if (r >= 1.0) discard;\n"
    "    float k = (0.85 * t * t + saturate(1.0 - r / 0.18)) * i.near * i.gain;\n"
    "    float sd = scene_depth(i.pos.xy, i.eye);\n"
    "    if (sd < ao.w) discard;\n"                    /* late: behind the gun or the HUD */
    "    float ws = scene_w(sd, i.eye);\n"
    "    float fade = saturate((ws - i.w) / max(i.rgbs.w, 1e-5));\n"
    "    return float4(i.rgbs.rgb * (k * fade), 0);\n"
    "}\n"
    "struct POut {\n"
    "    float4 pos : SV_Position;\n"
    "    nointerpolation uint light : TEXCOORD0;\n"
    "    nointerpolation uint eye : TEXCOORD1;\n"
    "    nointerpolation float lw : TEXCOORD2;\n"    /* the light's own w in this eye */
    "};\n"
    /* A square covering the light's range as the eye sees it, on the near
     * side of it; the whole view where the eye is in or near the range. */
    "POut vs_pool(uint id : SV_VertexID VIEW_IN) {\n"
    "    POut o;\n"
    "    uint view = VIEW_OF, e = min(view, 1u), g = id / 6u;\n"
    "    float2 c = kCorner[id % 6u];\n"
    "    float4 A = lightA[g];\n"
    "    float R = pool_range(g);\n"
    "    float3 d = A.xyz - eyePos[e].xyz;\n"
    "    float dist = length(d);\n"
    "    float4 clip;\n"
    "    if (dist < R * 1.5) {\n"
    "        clip = float4(c, 0.5, 1.0);\n"
    "    } else {\n"
    "        float q = dist - R;\n"
    "        float h = q * R / sqrt(dist * dist - R * R) * 1.2;\n"
    "        clip = to_clip(eyePos[e].xyz + d / dist * q + (c.x * camR.xyz + c.y * camU.xyz) * h, e);\n"
    "    }\n"
    "    o.pos = view < 2u ? clip : float4(0, 0, 0, 0);\n"
    "    o.light = g;\n"
    "    o.eye = e;\n"
    "    o.lw = to_clip(A.xyz, e).w;\n"
    "    return o;\n"
    "}\n"
    /* The world's point at a pixel of an eye's picture, from its depth. */
    "float3 world_at(float2 px, float d, uint e) {\n"
    "    uint b = e * 4u;\n"
    "    float4 n4 = float4(px.x * screen.z * 2.0 - 1.0, 1.0 - px.y * screen.w * 2.0, d, 1.0);\n"
    "    float4 h = float4(dot(eyeInv[b], n4), dot(eyeInv[b + 1u], n4), dot(eyeInv[b + 2u], n4), dot(eyeInv[b + 3u], n4));\n"
    "    return h.xyz / h.w;\n"
    "}\n"
    /* Screen-space shadow: from the lit point towards its light, a few
     * steps, each put into this eye's view and set against the scene's
     * depth there. Something nearer than the step by more than the bias and
     * less than an occluder's thickness is in the way (a wall far behind is
     * not). Only what the eye sees can cast; the light itself is never
     * reached (the last step stops short of it). */
    "float shadow_to(float3 p, float3 n, float3 lp, uint e, float2 at) {\n"
    "    if (opts.x < 0.5) return 1.0;\n"
    "    float3 a = p + n * opts.w;\n"
    "    float3 d = lp - a;\n"
    "    if (dot(d, d) < 1e-6) return 1.0;\n"
    "    float vis = 1.0, j = pixel_noise(at) * 0.9;\n"
    "    [loop] for (float s = 1.0; s <= opts.y; s += 1.0) {\n"
    "        float3 q = a + d * ((s + j) / (opts.y + 1.0));\n"
    "        float4 c = to_clip(q, e);\n"
    "        if (c.w <= 1e-3) break;\n"
    "        float2 ndc = c.xy / c.w;\n"
    "        if (abs(ndc.x) > 1.0 || abs(ndc.y) > 1.0) break;\n"
    "        float2 px = float2((ndc.x * 0.5 + 0.5) * screen.x, (0.5 - ndc.y * 0.5) * screen.y);\n"
    "        float gap = c.w - scene_w(scene_depth(px, e), e);\n"
    "        if (gap > opts.w && gap < opts.z) { vis = 0.0; break; }\n"
    "    }\n"
    "    return vis;\n"
    "}\n"
    /* A pixel of a light's square. Most of a square is not lit: the square
     * covers the light's range as the eye sees it (the whole view from in
     * or near it), and what is behind or in front of the range, or beside
     * it, gets nothing. Those pixels are left as early and as cheaply as
     * can be -- first by depth alone (a pixel whose w is further from the
     * light's own than the range cannot be within it), then by where it is
     * in the world -- and nothing is written for them (the pools are
     * screened on: nothing is what an unlit pixel added). Only a lit pixel
     * pays for its facing (from its neighbours' depths: derivatives could
     * not be taken after leaving pixels out) and its shadow. Before,
     * every pixel of every square was placed, faced and shaded: 3 ms a
     * frame on the headset with a dozen lamps. */
    /* The neighbour a facing is taken from, along s: of the pixel on each
     * side, the one whose depth is nearer the pixel's own. On an edge the
     * other side is another thing (a wall far behind a pillar), and a
     * facing taken across it points anywhere: a pixel the pool hardly
     * reaches came out lit full on, a speck on every edge in a lamp's
     * range, and four of them at half resolution. Its place and its depth.
     * Both sides are read (a ?: reads both), so each read is kept on the
     * picture and one off it counts as no neighbour. */
    "float3 same_side(float2 px, float2 s, float d, uint e) {\n"
    "    float2 a = px + s, b = px - s;\n"
    "    float da = scene_depth(min(a, screen.xy - 0.5), e);\n"
    "    float db = scene_depth(max(b, float2(0.5, 0.5)), e);\n"
    "    if (any(a >= screen.xy)) da = 1e30;\n"
    "    if (any(b < 0.0)) db = 1e30;\n"
    "    return abs(da - d) <= abs(db - d) ? float3(a, da) : float3(b, db);\n"
    "}\n"
    "float3 pool(POut i) {\n"
    "    uint e = i.eye;\n"
    "    float d = scene_depth(i.pos.xy, e);\n"
    "    float ws = scene_w(d, e);\n"
    "    float R = pool_range(i.light);\n"
    "    if (ws > 1e29 || abs(ws - i.lw) > R * eyeZ[e].z * 1.02) discard;\n"
    "    float3 p = world_at(i.pos.xy, d, e);\n"
    "    float4 A = lightA[i.light];\n"
    "    float3 L = A.xyz - p;\n"
    "    float dd = dot(L, L), R2 = R * R;\n"
    "    if (dd >= R2) discard;\n"
    "    float att = saturate(1.0 - dd / R2);\n"
    "    att *= att;\n"
    "    float gain = lightC[i.light].y > 0.0 ? lightC[i.light].y : 1.0;\n"
    /* ... nor the rim of the range, where the most the light could add is
     * under half a level of the picture's 255. */
    "    float3 rgb = lightB[i.light].rgb;\n"
    "    if (att * gain * counts.z * max(rgb.r, max(rgb.g, rgb.b)) < 0.002) discard;\n"
    "    float3 qx = same_side(i.pos.xy, float2(1.0, 0.0), d, e);\n"
    "    float3 qy = same_side(i.pos.xy, float2(0.0, 1.0), d, e);\n"
    "    float3 n = cross(world_at(qx.xy, qx.z, e) - p, world_at(qy.xy, qy.z, e) - p);\n"
    "    n = n * rsqrt(max(dot(n, n), 1e-20));\n"
    "    if (dot(n, eyePos[e].xyz - p) < 0.0) n = -n;\n"
    "    float ndl = saturate(dot(n, L * rsqrt(max(dd, 1e-12))));\n"
    /* The shadow only where the light reaches enough to show (a level of
     * the picture's 255), and as a branch: a ?: works out both its sides,
     * so the steps towards the light were taken for every pixel of every
     * light's square, lit or not -- most of what the shadows cost. */
    "    float lit = att * (0.25 + 0.75 * ndl) * gain;\n"
    "    float sh = 1.0;\n"
    "    [branch] if (lit > 0.004 && from_middle(i.pos.xy) < fov.x + fov.y)\n"
    "        sh = shadow_to(p, n, A.xyz, e, i.pos.xy);\n"
    /* Shadows 2 (research): red where a lit point is in shadow. */
    "    if (opts.x > 1.5) return float3((1.0 - sh) * (att > 0.0 ? 1.0 : 0.0), 0, 0) / max(counts.z, 1e-3);\n"
    "    return rgb * (lit * sh);\n"
    "}\n"
    /* Screened onto the picture (dst + light (1 - dst)): what the game drew
     * dark is lit, what it drew bright (Siberia's snow) cannot go past
     * white. Multiplied and added it washed out whole levels. */
    /* Ambient occlusion, full screen per eye: a few points round each
     * pixel's point in the world, on the side it faces, each set against
     * the scene's depth where it falls; one with the scene nearer is
     * blocked, the less the further in front the blocker is. Turned per
     * pixel so the few samples do not band. Multiplied onto the picture. */
    "struct AOut { float4 pos : SV_Position; nointerpolation uint eye : TEXCOORD0; };\n"
    "AOut vs_ao(uint id : SV_VertexID VIEW_IN) {\n"
    "    AOut o;\n"
    "    uint view = VIEW_OF;\n"
    "    float2 c = float2((id << 1) & 2, id & 2);\n"
    "    o.pos = view < 2u ? float4(c * float2(2, -2) + float2(-1, 1), 0.5, 1) : float4(0, 0, 0, 0);\n"
    "    o.eye = min(view, 1u);\n"
    "    return o;\n"
    "}\n"
    "float4 ps_ao(AOut i) : SV_Target {\n"
    "    uint e = i.eye, b = e * 4u;\n"
    "    float d = scene_depth(i.pos.xy, e);\n"
    "    float ws = scene_w(d, e);\n"
    "    float4 n4 = float4(i.pos.x * screen.z * 2.0 - 1.0, 1.0 - i.pos.y * screen.w * 2.0, d, 1.0);\n"
    "    float4 h = float4(dot(eyeInv[b], n4), dot(eyeInv[b + 1u], n4), dot(eyeInv[b + 2u], n4), dot(eyeInv[b + 3u], n4));\n"
    "    float3 p = h.xyz / h.w;\n"
    "    float3 n = cross(ddx(p), ddy(p));\n"
    "    n = n * rsqrt(max(dot(n, n), 1e-20));\n"
    "    if (dot(n, eyePos[e].xyz - p) < 0.0) n = -n;\n"
    "    float keep = saturate((fov.x + fov.y - from_middle(i.pos.xy)) / max(fov.y, 1e-4)) *\n"
    "                 saturate((fov.z - ws) / max(fov.w, 1e-4));\n"
    /* Research (RECOMP_D3D8_LIGHTS_ZCUT_SHOW): what late leaves alone,
     * magenta. After the derivatives, which a return before would leave
     * undefined for its neighbours. */
    "    if (eyeZ[0].w > 0.5 && d < ao.w) return float4(1, 0, 1, 1);\n"
    "    if (ws > 1e29 || keep <= 0.0) return float4(1, 1, 1, 1);\n"
    "    float3 t = abs(n.y) < 0.9 ? cross(n, float3(0, 1, 0)) : cross(n, float3(1, 0, 0));\n"
    "    t = t * rsqrt(max(dot(t, t), 1e-20));\n"
    "    float3 bt = cross(n, t);\n"
    "    float rot = pixel_noise(i.pos.xy) * 6.2831853;\n"
    "    float occ = 0.0, R = ao.y;\n"
    "    [loop] for (float k = 0.0; k < ao.z; k += 1.0) {\n"
    "        float a = rot + k * 2.39996, r = (k + 0.5) / ao.z;\n"
    "        float3 dir = t * (cos(a) * r) + bt * (sin(a) * r) + n * sqrt(max(1.0 - r * r, 0.0));\n"
    "        float3 q = p + n * 0.02 + dir * (R * (0.35 + 0.65 * frac(k * 0.618 + rot * 0.159)));\n"
    "        float4 c = to_clip(q, e);\n"
    "        if (c.w <= 1e-3) continue;\n"
    "        float2 nd = c.xy / c.w;\n"
    "        if (abs(nd.x) > 1.0 || abs(nd.y) > 1.0) continue;\n"
    "        float2 px = float2((nd.x * 0.5 + 0.5) * screen.x, (0.5 - nd.y * 0.5) * screen.y);\n"
    "        float gap = c.w - scene_w(scene_depth(px, e), e);\n"
    "        if (gap > 0.02) occ += saturate(R / gap);\n"
    "    }\n"
    "    float v = lerp(1.0, saturate(1.0 - ao.x * occ / max(ao.z, 1.0)), keep);\n"
    "    return float4(v, v, v, 1);\n"
    "}\n"
    "float4 ps_pool(POut i) : SV_Target { return float4(saturate(pool(i) * counts.z), 0); }\n";

/* Half resolution's shaders: compiled as kSource followed by this, and only
 * when the half pass is first wanted, so nothing here can stop the whole
 * pass from being made. A half pass draws both eyes at once into both
 * layers (multiview: the eye is the view, halfK[1].x 0), or one eye into
 * one layer (the view 0, the eye halfK[1].x): half_eye covers both. */
static const char kHalfSource[] =
    "SamplerState linearS : register(s10);\n"
    "#ifdef __spirv__\n"
    "Texture2DArray<float4> lightTex : register(t10);\n"
    "float4 light_at(float2 uv, uint view) { return lightTex.SampleLevel(linearS, float3(uv, (float)view), 0.0); }\n"
    "#else\n"
    "Texture2D<float4> lightTex : register(t10);\n"
    "float4 light_at(float2 uv, uint view) { return lightTex.SampleLevel(linearS, uv, 0.0); }\n"
    "#endif\n"
    "uint half_eye(uint view) { return min(view + (uint)halfK[1].x, 1u); }\n"
    "AOut vs_half(uint id : SV_VertexID VIEW_IN) {\n"
    "    AOut o;\n"
    "    float2 c = float2((id << 1) & 2, id & 2);\n"
    "    o.pos = float4(c * float2(2, -2) + float2(-1, 1), 0.5, 1);\n"
    "    o.eye = half_eye(VIEW_OF);\n"
    "    return o;\n"
    "}\n"
    /* 1. The farthest of the four depths under a half pixel (depthTex is
     * the scene's own here). */
    "float4 ps_down(AOut i) : SV_Target {\n"
    "    uint e = i.eye;\n"
    "    float2 p = floor(i.pos.xy) * 2.0, last = halfK[1].zw;\n"
    "    float d = scene_depth(min(p, last), e);\n"
    "    d = max(d, scene_depth(min(p + float2(1, 0), last), e));\n"
    "    d = max(d, scene_depth(min(p + float2(0, 1), last), e));\n"
    "    d = max(d, scene_depth(min(p + float2(1, 1), last), e));\n"
    "    return float4(d, 0, 0, 1);\n"
    "}\n"
    /* 2. The light (depthTex is the halved depth, screen the half size). */
    "AOut vs_ao_half(uint id : SV_VertexID VIEW_IN) {\n"
    "    AOut o;\n"
    "    float2 c = float2((id << 1) & 2, id & 2);\n"
    "    o.pos = float4(c * float2(2, -2) + float2(-1, 1), 0.5, 1);\n"
    "    o.eye = half_eye(VIEW_OF);\n"
    "    return o;\n"
    "}\n"
    "float4 ps_ao_half(AOut i) : SV_Target { return float4(0, 0, 0, ps_ao(i).r); }\n"
    "POut vs_pool_half(uint id : SV_VertexID VIEW_IN) {\n"
    "    POut o;\n"
    "    uint e = half_eye(VIEW_OF), g = id / 6u;\n"
    "    float2 c = kCorner[id % 6u];\n"
    "    float4 A = lightA[g];\n"
    "    float R = pool_range(g);\n"
    "    float3 d = A.xyz - eyePos[e].xyz;\n"
    "    float dist = length(d);\n"
    "    float4 clip;\n"
    "    if (dist < R * 1.5) {\n"
    "        clip = float4(c, 0.5, 1.0);\n"
    "    } else {\n"
    "        float q = dist - R;\n"
    "        float h = q * R / sqrt(dist * dist - R * R) * 1.2;\n"
    "        clip = to_clip(eyePos[e].xyz + d / dist * q + (c.x * camR.xyz + c.y * camU.xyz) * h, e);\n"
    "    }\n"
    "    o.pos = clip;\n"
    "    o.light = g;\n"
    "    o.eye = e;\n"
    "    o.lw = to_clip(A.xyz, e).w;\n"
    "    return o;\n"
    "}\n"
    "float4 ps_pool_half(POut i) : SV_Target { return float4(1.0 - saturate(pool(i) * counts.z), 1); }\n"
    /* 2b. The glows, when they too are drawn at half (glows_half): into an
     * image of their own, added up from nothing, with ps_glow (depthTex the
     * halved depth, so a glow fades against the farthest of four). */
    "GOut vs_glow_half(uint id : SV_VertexID VIEW_IN) { return glow_vert(id, half_eye(VIEW_OF)); }\n"
    /* 3. Onto the scene (depthTex is the scene's own again; drawn with
     * vs_ao, both eyes at once where the scene is layered).
     *
     * A filtered read takes four half pixels, and on an edge some of them
     * are another thing's: the wall behind a pillar's edge, or the pillar
     * in front of the wall -- and a thing two pixels thin is in no half
     * pixel at all, the halved depth being the farthest of four. Read
     * whole, the wall's light lands on the pillar's edge, white where the
     * pool is strong: the specks in a lamp-lit MapMaker maze.
     * So the four half pixels' depths (halfDepth, step 1's image) are set
     * against the pixel's own: all four its surface, the filtered read as
     * before; some, those alone, weighted as the filter weights them; none
     * (a thing too thin for the half image), the pixel left as the title
     * drew it rather than given what lights the thing behind. Its surface:
     * w within a tenth -- a floor seen at a degree below the horizon still
     * has the half pixel over it within that. */
    "#ifdef __spirv__\n"
    "Texture2DArray<float> halfDepth : register(t11);\n"
    "float half_depth(int2 p, uint view) { return halfDepth.Load(int4(p, (int)view, 0)); }\n"
    "float4 light_load(int2 p, uint view) { return lightTex.Load(int4(p, (int)view, 0)); }\n"
    "#else\n"
    "Texture2D<float> halfDepth : register(t11);\n"
    "float half_depth(int2 p, uint view) { return halfDepth.Load(int3(p, 0)); }\n"
    "float4 light_load(int2 p, uint view) { return lightTex.Load(int3(p, 0)); }\n"
    "#endif\n"
    "float4 light_px(AOut i) {\n"
    "    uint e = i.eye;\n"
    "    float d = scene_depth(i.pos.xy, e);\n"
    "    if (d < ao.w) discard;\n"      /* the gun, the HUD: left alone */
    "    float2 uv = min(i.pos.xy * halfK[0].xy, halfK[0].zw);\n"
    /* The four the filtered read takes: a half pixel n has its middle at
     * n + 0.5, a scene pixel at half its own place; the last half pixel
     * drawn from halfK[0] (its uv over a uv's worth of half a pixel). */
    "    float2 last = halfK[0].zw / halfK[0].xy * 0.5 - 0.5;\n"
    "    float2 t = i.pos.xy * 0.5 - 0.5, b = floor(t), f = t - b;\n"
    "    int2 p0 = int2(clamp(b, 0.0, last)), p1 = int2(clamp(b + 1.0, 0.0, last));\n"
    "    int2 p2 = int2(p1.x, p0.y), p3 = int2(p0.x, p1.y);\n"
    "    float wf = scene_w(d, e);\n"
    "    float4 wh = float4(scene_w(half_depth(p0, e), e), scene_w(half_depth(p2, e), e),\n"
    "                       scene_w(half_depth(p3, e), e), scene_w(half_depth(p1, e), e));\n"
    "    float4 same = step(abs(wh - wf), 0.1 * min(wh, float4(wf, wf, wf, wf)));\n"
    "    float4 L = float4(1.0, 1.0, 1.0, 1.0);\n"      /* nothing: as the title drew it */
    "    [branch] if (all(same > 0.5)) {\n"
    "        L = light_at(uv, e);\n"
    "    } else {\n"
    "        float4 k = float4((1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y) * same;\n"
    "        float s = k.x + k.y + k.z + k.w;\n"
    "        if (s > 0.0)\n"
    "            L = (light_load(p0, e) * k.x + light_load(p2, e) * k.y + light_load(p3, e) * k.z +\n"
    "                 light_load(p1, e) * k.w) / s;\n"
    "    }\n"
    "    return L;\n"
    "}\n"
    "float4 ps_comp_mul(AOut i) : SV_Target { float4 L = light_px(i); return float4(L.rgb * L.a, 1); }\n"
    "float4 ps_comp_add(AOut i) : SV_Target { float4 L = light_px(i); return float4(1.0 - L.rgb, 0); }\n"
    /* The glows' image added on (lightTex is it here), read filtered as it
     * is: light that misses an edge by a pixel shows less than light that
     * misses a thin thing in front of a lamp altogether, which light_px's
     * "none of its surface" would do. The gun and the HUD left alone. */
    "float4 ps_comp_glow(AOut i) : SV_Target {\n"
    "    if (scene_depth(i.pos.xy, i.eye) < ao.w) discard;\n"
    "    return float4(light_at(min(i.pos.xy * halfK[0].xy, halfK[0].zw), i.eye).rgb, 0);\n"
    "}\n";

static struct {
    int             tried, failed;
    RhiShader      *glow_vs, *glow_ps, *pool_vs, *pool_ps, *ao_vs, *ao_ps;
    RhiBuffer      *cb;
    RhiBlendState  *add, *screen, *mul;
    RhiDepthState  *depth;
    RhiRasterState *raster;
} g;

static RhiShader *compile(uint32_t stage, const char *entry, const char *target)
{
    RhiShaderSource src;
    RhiShader *s;
    char err[2048];

    memset(&src, 0, sizeof src);
    src.hlsl = kSource;
    src.len = sizeof kSource - 1;
    src.name = "lights";
    src.entry = entry;
    src.target = target;
    err[0] = 0;
    s = rhi_shader_create(stage, &src, err, sizeof err);
    if (!s)
        fprintf(stderr, "[D3D8] lights: the %s shader: %s\n", entry, err[0] ? err : "failed");
    return s;
}

static int create(void)
{
    RhiBufferDesc bd;
    RhiBlendDesc bl;
    RhiDepthDesc ds;
    RhiRasterDesc rd;

    if (g.failed) return 0;
    if (g.tried) return 1;
    g.tried = 1;
    g.failed = 1;
    if (!rhi_device_ready())
        return 0;
    if (!(g.glow_vs = compile(RHI_STAGE_VERTEX, "vs_glow", "vs_4_0")) ||
        !(g.glow_ps = compile(RHI_STAGE_PIXEL, "ps_glow", "ps_4_0")) ||
        !(g.pool_vs = compile(RHI_STAGE_VERTEX, "vs_pool", "vs_4_0")) ||
        !(g.pool_ps = compile(RHI_STAGE_PIXEL, "ps_pool", "ps_4_0")) ||
        !(g.ao_vs = compile(RHI_STAGE_VERTEX, "vs_ao", "vs_4_0")) ||
        !(g.ao_ps = compile(RHI_STAGE_PIXEL, "ps_ao", "ps_4_0")))
        return 0;
    memset(&bd, 0, sizeof bd);
    bd.size = sizeof(LightConstants);
    bd.usage = RHI_USAGE_DYNAMIC;
    bd.bind = RHI_BIND_UNIFORM;
    bd.cpu_access = RHI_CPU_WRITE;
    if (!(g.cb = rhi_buffer_create(&bd, NULL)))
        return 0;
    /* Glows: added. Pools: screened (dst + src (1 - dst)). Colour only. */
    memset(&bl, 0, sizeof bl);
    bl.enable = 1;
    bl.src = RHI_BLEND_ONE;
    bl.dst = RHI_BLEND_ONE;
    bl.op = bl.op_alpha = RHI_BLEND_OP_ADD;
    bl.src_alpha = RHI_BLEND_ZERO;
    bl.dst_alpha = RHI_BLEND_ONE;
    bl.write_mask = RHI_WRITE_R | RHI_WRITE_G | RHI_WRITE_B;
    if (!(g.add = rhi_blend_state_create(&bl)))
        return 0;
    bl.src = RHI_BLEND_INV_DEST_COLOR;
    if (!(g.screen = rhi_blend_state_create(&bl)))
        return 0;
    /* Ambient occlusion: the picture times the pass's (dst * src). */
    bl.src = RHI_BLEND_ZERO;
    bl.dst = RHI_BLEND_SRC_COLOR;
    if (!(g.mul = rhi_blend_state_create(&bl)))
        return 0;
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
    fprintf(stderr, "[D3D8] lights: drawn by the renderer (soft glows, pools of light)\n");
    return 1;
}

/* ── Half resolution ─────────────────────────────────────────────────── */

static struct {
    int            tried, failed;
    int            force;           /* xbox_D3D8SetLightsHalf: -1 as the settings say */
    RhiShader     *down_vs, *down_ps, *ao_vs, *ao_ps, *pool_vs, *pool_ps, *mul_ps, *add_ps;
    RhiShader     *glow_vs, *glow_comp_ps;     /* the glows at half (glows_half) */
    RhiBlendState *opaque, *only_a;
    RhiSampler    *linear;
    RhiImage      *depth_img, *light_img, *glow_img;   /* glow_img: made when first wanted */
    RhiView       *depth_rtv[2], *light_rtv[2], *glow_rtv[2], *depth_srv, *light_srv, *glow_srv;
    RhiView       *depth_all, *light_all, *glow_all;  /* both layers at once (multiview), where layered */
    unsigned       w, h, layers;    /* the two images': half the scene image's, rounded up */
    unsigned long  drawn, glows_drawn;
    int            dense;           /* glow overdraw justifies the extra passes */
    int            glows;           /* RECOMP_D3D8_GLOWS_HALF: -2 not read yet, -1 as the governor says */
    int            eyes;            /* RECOMP_D3D8_LIGHTS_HALF_EYES: -1 not read yet */
    int            said;            /* how it was drawn, last said: 1 an eye at a time, 2 both */
} hf = { 0, 0, -1, .glows = -2, .eyes = -1 };

/* 1 on, 0 off, -1 as the settings say (the PERFORMANCE page's row): for an
 * A/B (RECOMP_VR_AB=lights_half). */
void xbox_D3D8SetLightsHalf(int on)
{
    hf.force = on < 0 ? -1 : on ? 1 : 0;
}

/* 0 the whole pass, 1 half resolution, -1 asked for and could not be made. */
int xbox_D3D8LightsHalfState(void)
{
    int want = hf.force >= 0 ? hf.force : xbox_vr_lights_half();

    return !want ? 0 : hf.failed ? -1 : 1;
}

/* The glows at half too: while the governor has them there
 * (xbox_vr_glows_half), or as RECOMP_D3D8_GLOWS_HALF=0/1 says (an A/B). */
static int glows_half_wanted(void)
{
    if (hf.glows == -2) {
        const char *v = getenv("RECOMP_D3D8_GLOWS_HALF");
        hf.glows = v && *v ? (strcmp(v, "0") != 0) : -1;
        if (hf.glows >= 0)
            fprintf(stderr, "[D3D8] lights: glows %s (RECOMP_D3D8_GLOWS_HALF)\n",
                    hf.glows ? "always at half resolution" : "never at half resolution");
    }
    if (hf.glows >= 0)
        return hf.glows;
#ifdef __ANDROID__
    if (!hf.dense)
        return 0;
#endif
    return xbox_vr_glows_half();
}

static RhiShader *half_compile(const char *all, uint32_t len, uint32_t stage, const char *entry,
                               const char *target)
{
    RhiShaderSource src;
    RhiShader *s;
    char err[2048];

    memset(&src, 0, sizeof src);
    src.hlsl = all;
    src.len = len;
    src.name = "lights (half resolution)";
    src.entry = entry;
    src.target = target;
    err[0] = 0;
    s = rhi_shader_create(stage, &src, err, sizeof err);
    if (!s)
        fprintf(stderr, "[D3D8] lights: half resolution's %s shader: %s\n", entry, err[0] ? err : "failed");
    return s;
}

static int half_create(void)
{
    RhiBlendDesc bl;
    RhiSamplerDesc sd;
    char *all;
    uint32_t len = (uint32_t)(sizeof kSource - 1 + sizeof kHalfSource - 1);
    int ok;

    if (hf.failed) return 0;
    if (hf.tried) return 1;
    hf.tried = 1;
    hf.failed = 1;
    if (!(all = (char *)malloc(len + 1)))
        return 0;
    memcpy(all, kSource, sizeof kSource - 1);
    memcpy(all + sizeof kSource - 1, kHalfSource, sizeof kHalfSource);
    ok = (hf.down_vs = half_compile(all, len, RHI_STAGE_VERTEX, "vs_half", "vs_4_0")) &&
         (hf.down_ps = half_compile(all, len, RHI_STAGE_PIXEL, "ps_down", "ps_4_0")) &&
         (hf.ao_vs = half_compile(all, len, RHI_STAGE_VERTEX, "vs_ao_half", "vs_4_0")) &&
         (hf.ao_ps = half_compile(all, len, RHI_STAGE_PIXEL, "ps_ao_half", "ps_4_0")) &&
         (hf.pool_vs = half_compile(all, len, RHI_STAGE_VERTEX, "vs_pool_half", "vs_4_0")) &&
         (hf.pool_ps = half_compile(all, len, RHI_STAGE_PIXEL, "ps_pool_half", "ps_4_0")) &&
         (hf.mul_ps = half_compile(all, len, RHI_STAGE_PIXEL, "ps_comp_mul", "ps_4_0")) &&
         (hf.add_ps = half_compile(all, len, RHI_STAGE_PIXEL, "ps_comp_add", "ps_4_0")) &&
         (hf.glow_vs = half_compile(all, len, RHI_STAGE_VERTEX, "vs_glow_half", "vs_4_0")) &&
         (hf.glow_comp_ps = half_compile(all, len, RHI_STAGE_PIXEL, "ps_comp_glow", "ps_4_0"));
    free(all);
    if (ok) {
        /* The halved depth: written as it is. The occlusion: alpha alone. */
        memset(&bl, 0, sizeof bl);
        bl.src = bl.src_alpha = RHI_BLEND_ONE;
        bl.dst = bl.dst_alpha = RHI_BLEND_ZERO;
        bl.op = bl.op_alpha = RHI_BLEND_OP_ADD;
        bl.write_mask = RHI_WRITE_ALL;
        ok = (hf.opaque = rhi_blend_state_create(&bl)) != NULL;
        bl.write_mask = RHI_WRITE_A;
        ok = ok && (hf.only_a = rhi_blend_state_create(&bl)) != NULL;
    }
    if (ok) {
        memset(&sd, 0, sizeof sd);
        sd.filter = RHI_FILTER_LINEAR;
        sd.address_u = sd.address_v = sd.address_w = RHI_ADDRESS_CLAMP;
        sd.max_lod = 1000.0f;
        ok = (hf.linear = rhi_sampler_create(&sd)) != NULL;
    }
    if (!ok) {
        fprintf(stderr, "[D3D8] lights: half resolution could not be made; the whole pass is drawn\n");
        return 0;
    }
    hf.failed = 0;
    return 1;
}

static void half_images_free(void)
{
    int i;

    for (i = 0; i < 2; i++) {
        rhi_view_destroy(hf.depth_rtv[i]);
        rhi_view_destroy(hf.light_rtv[i]);
        rhi_view_destroy(hf.glow_rtv[i]);
        hf.depth_rtv[i] = hf.light_rtv[i] = hf.glow_rtv[i] = NULL;
    }
    rhi_view_destroy(hf.depth_all);
    rhi_view_destroy(hf.light_all);
    rhi_view_destroy(hf.glow_all);
    hf.depth_all = hf.light_all = hf.glow_all = NULL;
    rhi_view_destroy(hf.depth_srv);
    rhi_view_destroy(hf.light_srv);
    rhi_view_destroy(hf.glow_srv);
    hf.depth_srv = hf.light_srv = hf.glow_srv = NULL;
    rhi_image_destroy(hf.depth_img);
    rhi_image_destroy(hf.light_img);
    rhi_image_destroy(hf.glow_img);
    hf.depth_img = hf.light_img = hf.glow_img = NULL;
    hf.w = hf.h = hf.layers = 0;
}

/* One of the two images and its views: a layer an eye to draw into, every
 * layer to draw into at once (multiview; where layered, NULL if it cannot be
 * made), and all of it to read (an array on Vulkan, as the shaders declare
 * it there). */
static int half_image(RhiFormat format, unsigned w, unsigned h, unsigned n, RhiImage **img, RhiView **rtv,
                      RhiView **all, RhiView **srv)
{
    RhiImageDesc d;
    RhiViewDesc vd;
    unsigned i;

    memset(&d, 0, sizeof d);
    d.type = RHI_IMAGE_2D;
    d.width = w;
    d.height = h;
    d.depth = n;
    d.mip_levels = 1;
    d.format = format;
    d.samples = 1;
    d.usage = RHI_USAGE_DEFAULT;
    d.bind = RHI_BIND_SAMPLED | RHI_BIND_RENDER_TARGET;
    d.whole = 1;                        /* never foveated: see half_draw */
    if (!(*img = rhi_image_create(&d, NULL)))
        return 0;
    for (i = 0; i < n; i++) {
        memset(&vd, 0, sizeof vd);
        vd.format = format;
        vd.dim = n > 1 ? RHI_VIEW_DIM_2D_ARRAY : RHI_VIEW_DIM_2D;
        vd.mip_count = 1;
        vd.base_layer = i;
        vd.layer_count = 1;
        if (!(rtv[i] = rhi_view_create(*img, RHI_VIEW_RENDER_TARGET, &vd)))
            return 0;
    }
    if (n > 1) {
        memset(&vd, 0, sizeof vd);
        vd.format = format;
        vd.dim = RHI_VIEW_DIM_2D_ARRAY;
        vd.mip_count = 1;
        vd.layer_count = n;
        *all = rhi_view_create(*img, RHI_VIEW_RENDER_TARGET, &vd);
    }
    memset(&vd, 0, sizeof vd);
    vd.format = format;
    vd.dim = n > 1 || strcmp(rhi_backend_name(), "vulkan") == 0 ? RHI_VIEW_DIM_2D_ARRAY : RHI_VIEW_DIM_2D;
    vd.mip_count = 1;
    vd.layer_count = n;
    return (*srv = rhi_view_create(*img, RHI_VIEW_SAMPLED, &vd)) != NULL;
}

/* The glows' image, beside the other two: made the first time the glows are
 * drawn at half, and kept with them. */
static int half_glow_image(void)
{
    if (hf.glow_img)
        return 1;
    if (half_image(RHI_FORMAT_R8G8B8A8_UNORM, hf.w, hf.h, hf.layers, &hf.glow_img, hf.glow_rtv, &hf.glow_all,
                   &hf.glow_srv))
        return 1;
    half_images_free();
    hf.failed = 1;
    fprintf(stderr, "[D3D8] lights: half resolution's image for the glows could not be made; the whole "
            "pass is drawn\n");
    return 0;
}

/* The images, (re)made for the scene image's size and layers; the glows'
 * too where `glows`. */
static int half_images(RhiImage *scene, int layers, int glows)
{
    RhiImageDesc d;
    unsigned n = layers > 1 ? 2u : 1u, w, h;

    if (!scene)
        return 0;
    rhi_image_get_desc(scene, &d);
    w = (d.width + 1) / 2;
    h = (d.height + 1) / 2;
    if (hf.light_img && hf.w == w && hf.h == h && hf.layers == n)
        return !glows || half_glow_image();
    half_images_free();
    if (!w || !h ||
        !half_image(RHI_FORMAT_R32_FLOAT, w, h, n, &hf.depth_img, hf.depth_rtv, &hf.depth_all, &hf.depth_srv) ||
        !half_image(RHI_FORMAT_R8G8B8A8_UNORM, w, h, n, &hf.light_img, hf.light_rtv, &hf.light_all,
                    &hf.light_srv)) {
        half_images_free();
        hf.failed = 1;
        fprintf(stderr, "[D3D8] lights: half resolution's %ux%u images could not be made; the whole pass "
                "is drawn\n", w, h);
        return 0;
    }
    hf.w = w;
    hf.h = h;
    hf.layers = n;
    fprintf(stderr, "[D3D8] lights: at half resolution: %ux%u for a %ux%u scene, %u layer(s)\n", w, h,
            d.width, d.height, n);
    return !glows || half_glow_image();
}

/* Steps 1 and 2 for both eyes: the scene's depth (`depth`, w x h of it drawn
 * into) halved, and the light worked out from that. `c` is the pass's
 * constants; the caller has saved the output and set the states every draw
 * of the pass shares. Leaves texture 9 unbound.
 *
 * Where the images are layered both eyes are drawn at once, into both
 * layers, the way the scene is (multiview: two passes, not four). Drawn an
 * eye at a time, the right eye alone into the second layer, the Quest 3
 * showed the right eye torn into lines and patches that did not match the
 * picture, starting seconds after the pools came back (Siberia's interior).
 * Foveated too: the half images are never drawn with the density map
 * (RhiImageDesc.whole), which is made for the eyes' size and would be made
 * again twice a frame for theirs; a quarter of the pixels needs no
 * foveating. They used to be drawn an eye at a time there, and that cost
 * more than foveation saved: with the glows at half too, five passes and
 * about 2 ms of the GPU a title frame against one pass and 0.2-0.5 ms
 * whole (the ice arena, Quest 3, foveation medium).
 * RECOMP_D3D8_LIGHTS_HALF_EYES=1 asks for an eye at a time (research). */
static int half_draw(const LightConstants *full, RhiView *depth, unsigned w, unsigned h, int count,
                     int pools, int ao, int glows)
{
    static LightConstants c;
    RhiView *none = NULL, *depth_rt[2], *light_rt[2], *glow_rt[2];
    RhiViewport vp;
    unsigned w2 = (w + 1) / 2, h2 = (h + 1) / 2, e, passes;
    float bf[4] = { 1, 1, 1, 1 }, one[4] = { 1, 1, 1, 1 }, zero[4] = { 0, 0, 0, 0 };
    void *mapped;
    int both, light = ao > 0 || pools;

    if (hf.eyes < 0) {
        const char *v = getenv("RECOMP_D3D8_LIGHTS_HALF_EYES");     /* research */
        hf.eyes = v && *v && strcmp(v, "0") != 0;
    }
    both = hf.layers > 1 && hf.depth_all && hf.light_all && (!glows || hf.glow_all) && !hf.eyes;
    if (both) {
        passes = 1;
        depth_rt[0] = hf.depth_all;
        light_rt[0] = hf.light_all;
        glow_rt[0] = hf.glow_all;
    } else {
        passes = hf.layers;
        for (e = 0; e < 2; e++) {
            depth_rt[e] = hf.depth_rtv[e];
            light_rt[e] = hf.light_rtv[e];
            glow_rt[e] = hf.glow_rtv[e];
        }
    }
    if (hf.said != (both ? 2 : 1)) {
        hf.said = both ? 2 : 1;
        if (hf.layers > 1)
            fprintf(stderr, "[D3D8] lights: half resolution drawn %s%s\n",
                    both ? "for both eyes at once" :
                    hf.eyes ? "an eye at a time (RECOMP_D3D8_LIGHTS_HALF_EYES)" :
                    "an eye at a time (no layered target)",
                    both && xbox_vr_foveated() ? ", not foveated (the eyes' scene is)" : "");
    }

    vp.x = vp.y = 0.0f;
    vp.width = (float)w2;
    vp.height = (float)h2;
    vp.min_depth = 0.0f;
    vp.max_depth = 1.0f;
    memcpy(&c, full, sizeof c);
    c.screen[0] = (float)w2;
    c.screen[1] = (float)h2;
    c.screen[2] = 1.0f / (float)w2;
    c.screen[3] = 1.0f / (float)h2;
    c.half_k[1][2] = (float)(w - 1);
    c.half_k[1][3] = (float)(h - 1);
    /* Only the part drawn is loaded, cleared and stored (dynamic resolution). */
    rhi_image_set_render_extent(hf.depth_img, w2, h2);
    rhi_image_set_render_extent(hf.light_img, w2, h2);
    if (glows)
        rhi_image_set_render_extent(hf.glow_img, w2, h2);
    /* 1. Both eyes' depth first: the light then reads the halved depth of
     * its eye from an image nothing is drawing into. Drawn at once, the eye
     * is the view and halfK[1].x 0 (half_eye). */
    for (e = 0; e < passes; e++) {
        c.half_k[1][0] = (float)e;
        if (!(mapped = rhi_buffer_map(g.cb, RHI_MAP_WRITE_DISCARD)))
            return 0;
        memcpy(mapped, &c, sizeof c);
        rhi_buffer_unmap(g.cb);
        rhi_set_textures(9, 1, &depth);
        rhi_set_render_target(depth_rt[e], NULL);
        rhi_set_viewports(1, &vp);
        rhi_set_shader(RHI_STAGE_VERTEX, hf.down_vs);
        rhi_set_shader(RHI_STAGE_PIXEL, hf.down_ps);
        rhi_set_blend_state(hf.opaque, bf, 0xFFFFFFFF);
        rhi_draw(3, 0);
    }
    rhi_set_textures(9, 1, &none);
    /* 2. The light: nothing occluded and nothing lit to begin with. */
    for (e = 0; light && e < passes; e++) {
        c.half_k[1][0] = (float)e;
        if (!(mapped = rhi_buffer_map(g.cb, RHI_MAP_WRITE_DISCARD)))
            return 0;
        memcpy(mapped, &c, sizeof c);
        rhi_buffer_unmap(g.cb);
        rhi_set_render_target(light_rt[e], NULL);
        rhi_clear_color(light_rt[e], one);
        rhi_set_viewports(1, &vp);
        rhi_set_textures(9, 1, &hf.depth_srv);
        if (ao > 0) {
            rhi_set_shader(RHI_STAGE_VERTEX, hf.ao_vs);
            rhi_set_shader(RHI_STAGE_PIXEL, hf.ao_ps);
            rhi_set_blend_state(hf.only_a, bf, 0xFFFFFFFF);
            rhi_draw(3, 0);
        }
        if (pools) {
            rhi_set_shader(RHI_STAGE_VERTEX, hf.pool_vs);
            rhi_set_shader(RHI_STAGE_PIXEL, hf.pool_ps);
            rhi_set_blend_state(g.mul, bf, 0xFFFFFFFF);
            rhi_draw((uint32_t)(6 * count), 0);
        }
    }
    /* 2b. The glows (glows_half): added up from nothing, each fading
     * against the halved depth as it does against the scene's. */
    for (e = 0; glows && e < passes; e++) {
        c.half_k[1][0] = (float)e;
        if (!(mapped = rhi_buffer_map(g.cb, RHI_MAP_WRITE_DISCARD)))
            return 0;
        memcpy(mapped, &c, sizeof c);
        rhi_buffer_unmap(g.cb);
        rhi_set_render_target(glow_rt[e], NULL);
        rhi_clear_color(glow_rt[e], zero);
        rhi_set_viewports(1, &vp);
        rhi_set_textures(9, 1, &hf.depth_srv);
        rhi_set_shader(RHI_STAGE_VERTEX, hf.glow_vs);
        rhi_set_shader(RHI_STAGE_PIXEL, g.glow_ps);
        rhi_set_blend_state(g.add, bf, 0xFFFFFFFF);
        rhi_draw((uint32_t)(6 * count), 0);
    }
    rhi_set_textures(9, 1, &none);
    return 1;
}

/* The pass, made where the title asks for it and drawn by
 * d3d8_lights_flush: then and there, or late. */
static struct {
    int            on;              /* late: -1 not read yet */
    int            queued;
    int            drawn_late;      /* this frame's pass was drawn late (d3d8_lights_drawn_late) */
    int            count, pools, ao, layers;
    unsigned       w, h;
    LightConstants c;
} q = { -1 };

static int late_wanted(void)
{
    if (q.on < 0) {
        /* On by default in VR (two headset runs of
         * RECOMP_VR_AB=lights_late: 1.7-1.8 ms of the GPU's 10-14 a title
         * frame, 15-16% less, over 110,000 frames, and nothing seen to
         * differ); off without a headset, where it was only looked at. */
        q.on = recomp_config_int("RECOMP_D3D8_LIGHTS_LATE", "vr_lights_late", xbox_vr_enabled() ? 1 : 0);
        if (q.on < 0 || q.on > 2)
            q.on = 0;
    }
    return q.on;
}

void xbox_D3D8SetLightsLate(int on)
{
    q.on = on < 0 ? 0 : on > 2 ? 2 : on;
}

int d3d8_lights_queued(void)
{
    return q.queued;
}

/* This frame's pass is drawn, late: what comes after it is not lit. */
int d3d8_lights_drawn_late(void)
{
    return q.drawn_late;
}

void d3d8_lights_frame_end(void)
{
    q.drawn_late = 0;
}

/* 2 (research): never before a 2D draw, so at the present unless a copy,
 * a clear or a change of target comes first -- what the frame saves at most,
 * with the lights over the HUD and fades. */
int d3d8_lights_late_level(void)
{
    return late_wanted();
}

/* Where late passes were drawn, said every 3000 (research: which flush
 * points a title's frames reach). */
static void late_count(const char *why)
{
    static struct { const char *why; unsigned long n; } at[8];
    static unsigned long total;
    int i;

    for (i = 0; i < 8 && at[i].why && strcmp(at[i].why, why) != 0; i++)
        ;
    if (i < 8) {
        if (!at[i].why) {
            at[i].why = why;
            fprintf(stderr, "[D3D8] lights: drawn late, first at %s\n", why);
        }
        at[i].n++;
    }
    if (++total % 3000 == 0) {
        char line[256];
        size_t len = 0;
        line[0] = 0;
        for (i = 0; i < 8 && at[i].why; i++)
            len += (size_t)snprintf(line + len, sizeof line - len, "%s%s %lu", i ? ", " : "", at[i].why,
                                    at[i].n);
        fprintf(stderr, "[D3D8] lights: drawn late %lu times: %s\n", total, line);
    }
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

static int mat_inverse(float out[16], const float m[16])
{
    double inv[16], det;
    int i;

    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
    det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (fabs(det) < 1e-30)
        return 0;
    for (i = 0; i < 16; i++)
        out[i] = (float)(inv[i] / det);
    return 1;
}

/* One eye's constants from its clip matrix M (column vectors, by rows). */
static int eye_setup(LightConstants *c, int e, const float m[16])
{
    float inv[16];
    const float *zr = m + 8, *wr = m + 12;
    int i, big = 0;
    double a, b, det, s[3];

    if (!mat_inverse(inv, m))
        return 0;
    for (i = 0; i < 4; i++) {
        memcpy(c->eye_m[e * 4 + i], m + i * 4, 4 * sizeof(float));
        memcpy(c->eye_inv[e * 4 + i], inv + i * 4, 4 * sizeof(float));
    }
    /* z = a w + b for every point (a perspective projection's depth is a
     * function of its w): a from the largest of w's terms. */
    for (i = 1; i < 3; i++)
        if (fabsf(wr[i]) > fabsf(wr[big]))
            big = i;
    if (fabsf(wr[big]) < 1e-12f)
        return 0;
    a = (double)zr[big] / wr[big];
    b = (double)zr[3] - a * wr[3];
    c->eye_z[e][0] = (float)a;
    c->eye_z[e][1] = (float)b;
    c->eye_z[e][2] = sqrtf(wr[0] * wr[0] + wr[1] * wr[1] + wr[2] * wr[2]);
    c->eye_z[e][3] = 0.0f;
    /* The eye: where x, y and w are all 0. */
    {
        const float *r0 = m, *r1 = m + 4, *r3 = m + 12;
        det = (double)r0[0] * (r1[1] * r3[2] - r1[2] * r3[1]) - (double)r0[1] * (r1[0] * r3[2] - r1[2] * r3[0]) +
              (double)r0[2] * (r1[0] * r3[1] - r1[1] * r3[0]);
        if (fabs(det) < 1e-30)
            return 0;
        {
            double q0 = -r0[3], q1 = -r1[3], q3 = -r3[3];
            s[0] = (q0 * (r1[1] * r3[2] - r1[2] * r3[1]) - r0[1] * (q1 * r3[2] - r1[2] * q3) +
                    r0[2] * (q1 * r3[1] - r1[1] * q3)) / det;
            s[1] = (r0[0] * (q1 * r3[2] - r1[2] * q3) - q0 * (r1[0] * r3[2] - r1[2] * r3[0]) +
                    r0[2] * (r1[0] * q3 - q1 * r3[0])) / det;
            s[2] = (r0[0] * (r1[1] * q3 - q1 * r3[1]) - r0[1] * (r1[0] * q3 - q1 * r3[0]) +
                    q0 * (r1[0] * r3[1] - r1[1] * r3[0])) / det;
        }
    }
    c->eye_pos[e][0] = (float)s[0];
    c->eye_pos[e][1] = (float)s[1];
    c->eye_pos[e][2] = (float)s[2];
    c->eye_pos[e][3] = 1.0f;
    return 1;
}

/* The queued pass, drawn now: where it was asked for, or late. `why` says
 * which flush point drew it late (NULL: where asked for). */
void d3d8_lights_flush(const char *why)
{
    RhiView *rtv, *depth, *none = NULL;
    RhiOutputState saved;
    RhiViewport vp;
    unsigned w, h;
    int layers, half, pa_half, glows_half;
    float bf[4] = { 1, 1, 1, 1 };
    void *mapped;

    if (!q.queued)
        return;
    q.queued = 0;
    q.drawn_late = why != NULL;
    /* The scene's own target and depth, whatever the title has bound by now
     * (at its present it may have bound anything). */
    if (!d3d8_lights_target(&rtv, &depth, &w, &h, &layers, 1) || w != q.w || h != q.h ||
        layers != q.layers) {
        static int said;
        if (!said++)
            fprintf(stderr, "[D3D8] lights: a queued pass not drawn (at %s): the scene's target changed\n",
                    why ? why : "the title's call");
        return;
    }
    /* Half resolution, where asked for and where it can be made: the pools
     * and the occlusion from images of half the size (above), and the glows
     * too while the governor has them there. */
    pa_half = (q.ao > 0 || q.pools) && (hf.force >= 0 ? hf.force : xbox_vr_lights_half());
    glows_half = q.count > 0 && glows_half_wanted();
    half = (pa_half || glows_half) && w >= 32 && h >= 32 && half_create() &&
           half_images(rhi_view_image(rtv), layers, glows_half);

    /* The GPU's time by pass (rhi_pass_tag): these passes, then whatever
     * the frame draws after them. */
    rhi_pass_tag("the lights");
    rhi_output_save(&saved);
    rhi_set_vertex_layout(NULL);
    rhi_set_topology(RHI_TOPOLOGY_TRIANGLES);
    rhi_set_uniform_buffers(RHI_STAGE_VERTEX, 7, 1, &g.cb);
    rhi_set_uniform_buffers(RHI_STAGE_PIXEL, 7, 1, &g.cb);
    rhi_set_depth_state(g.depth, 0);
    rhi_set_raster_state(g.raster);
    if (half && !half_draw(&q.c, depth, w, h, q.count, pa_half && q.pools, pa_half ? q.ao : 0, glows_half))
        half = 0;                       /* (a buffer could not be mapped: the whole pass) */
    if (!half)
        pa_half = glows_half = 0;
    if (half) {
        /* A scene pixel to the light image's uv, and the last uv with
         * light in it (the part drawn, a half pixel in). */
        q.c.half_k[0][0] = 0.5f / (float)hf.w;
        q.c.half_k[0][1] = 0.5f / (float)hf.h;
        q.c.half_k[0][2] = ((float)((w + 1) / 2) - 0.5f) / (float)hf.w;
        q.c.half_k[0][3] = ((float)((h + 1) / 2) - 0.5f) / (float)hf.h;
    }
    if (!(mapped = rhi_buffer_map(g.cb, RHI_MAP_WRITE_DISCARD))) {
        rhi_output_restore(&saved);
        rhi_pass_tag("after the lights");
        return;
    }
    memcpy(mapped, &q.c, sizeof q.c);
    rhi_buffer_unmap(g.cb);

    vp.x = vp.y = 0.0f;
    vp.width = (float)w;
    vp.height = (float)h;
    vp.min_depth = 0.0f;
    vp.max_depth = 1.0f;
    /* The depth is a shader input here, so nothing may hold it as depth. */
    rhi_set_render_target(rtv, NULL);
    rhi_set_viewports(1, &vp);
    rhi_set_textures(9, 1, &depth);
    if (pa_half) {
        /* 3. The half pass's light onto the scene: the picture times
         * (occlusion x what the pools leave dark), then plus the light. */
        rhi_set_textures(10, 1, &hf.light_srv);
        rhi_set_textures(11, 1, &hf.depth_srv);     /* step 1's depth: which half pixels are the pixel's surface */
        rhi_set_samplers(10, 1, &hf.linear);
        rhi_set_shader(RHI_STAGE_VERTEX, g.ao_vs);
        /* Without AO the composite is dst * L + (1 - L). Screen blending
         * (1 - L) computes that in one draw with one edge-aware lookup.
         * Keep both draws when the AO alpha also modulates the picture. */
        int screen = 0;
#ifdef __ANDROID__
        screen = q.pools && !q.ao;
#endif
        if (!screen) {
            rhi_set_shader(RHI_STAGE_PIXEL, hf.mul_ps);
            rhi_set_blend_state(g.mul, bf, 0xFFFFFFFF);
            rhi_draw(3, 0);
        }
        if (q.pools) {
            rhi_set_shader(RHI_STAGE_PIXEL, hf.add_ps);
            rhi_set_blend_state(screen ? g.screen : g.add, bf, 0xFFFFFFFF);
            rhi_draw(3, 0);
        }
        rhi_set_textures(10, 1, &none);
        rhi_set_textures(11, 1, &none);
        if (!hf.drawn++)
            fprintf(stderr, "[D3D8] lights: first drawn at half resolution (%ux%u of %ux%u)%s%s\n",
                    (w + 1) / 2, (h + 1) / 2, w, h, q.ao > 0 ? ", ambient occlusion" : "",
                    q.pools ? ", pools" : "");
    }
    if (!pa_half && q.ao > 0) {
        /* First, so the lights below brighten what it darkened. */
        rhi_set_shader(RHI_STAGE_VERTEX, g.ao_vs);
        rhi_set_shader(RHI_STAGE_PIXEL, g.ao_ps);
        rhi_set_blend_state(g.mul, bf, 0xFFFFFFFF);
        rhi_draw(3, 0);
    }
    if (!pa_half && q.pools) {
        rhi_set_shader(RHI_STAGE_VERTEX, g.pool_vs);
        rhi_set_shader(RHI_STAGE_PIXEL, g.pool_ps);
        rhi_set_blend_state(g.screen, bf, 0xFFFFFFFF);
        rhi_draw((uint32_t)(6 * q.count), 0);
    }
    if (glows_half) {
        /* The glows' half image added on, a filtered read a pixel. */
        rhi_set_textures(10, 1, &hf.glow_srv);
        rhi_set_samplers(10, 1, &hf.linear);
        rhi_set_shader(RHI_STAGE_VERTEX, g.ao_vs);
        rhi_set_shader(RHI_STAGE_PIXEL, hf.glow_comp_ps);
        rhi_set_blend_state(g.add, bf, 0xFFFFFFFF);
        rhi_draw(3, 0);
        rhi_set_textures(10, 1, &none);
        if (!hf.glows_drawn++)
            fprintf(stderr, "[D3D8] lights: glows first drawn at half resolution (%ux%u of %ux%u)\n",
                    (w + 1) / 2, (h + 1) / 2, w, h);
    } else if (q.count > 0) {
        rhi_set_shader(RHI_STAGE_VERTEX, g.glow_vs);
        rhi_set_shader(RHI_STAGE_PIXEL, g.glow_ps);
        rhi_set_blend_state(g.add, bf, 0xFFFFFFFF);
        rhi_draw((uint32_t)(6 * q.count), 0);
    }
    rhi_set_textures(9, 1, &none);
    rhi_output_restore(&saved);
    rhi_pass_tag("after the lights");
    if (why)
        late_count(why);
    {
        static int said;
        if (!said++)
            fprintf(stderr, "[D3D8] lights: first drawn, %d light(s), %ux%u, %d layer(s)%s%s%s\n", q.count,
                    w, h, layers, layers > 1 ? ", each eye's matrix" : "", q.pools ? ", with pools" : "",
                    why ? ", late" : "");
    }
}

/* How much of an eye's picture the glows' squares cover, the eyes averaged:
 * 1 is one eye's picture covered once. Each square's corners are placed as
 * glow_vert places them and its box on the picture counted (the corners
 * outside the disc are discarded, not skipped: they cost a little still); a
 * square crossing the eye's plane counts as the whole picture. What the
 * glows cost follows this, so it is said every 300 passes (Siberia's
 * floodlights). */
static float glow_cover(const LightConstants *c, int count, int eyes)
{
    float sum = 0.0f;
    int e, i, k, j, r;

    for (e = 0; e < eyes; e++)
        for (i = 0; i < count; i++) {
            const float *A = c->a[i];
            float d[3], dist, s, lo[2] = { 1e30f, 1e30f }, hi[2] = { -1e30f, -1e30f };
            int behind = 0;

            if (c->b[i][3] <= 0.0f)
                continue;
            for (k = 0; k < 3; k++)
                d[k] = c->eye_pos[e][k] - A[k];
            dist = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            if (dist < 1e-4f)
                dist = 1e-4f;
            s = (0.5f * A[3] < 0.3f * dist ? 0.5f * A[3] : 0.3f * dist) / dist;
            for (k = 0; k < 4; k++) {
                float cx = (k & 1) ? 1.0f : -1.0f, cy = (k & 2) ? 1.0f : -1.0f, p[3], clip[4];
                for (j = 0; j < 3; j++)
                    p[j] = A[j] + d[j] * s + (cx * c->cam_r[j] + cy * c->cam_u[j]) * A[3];
                for (r = 0; r < 4; r++) {
                    const float *row = c->eye_m[e * 4 + r];
                    clip[r] = row[0] * p[0] + row[1] * p[1] + row[2] * p[2] + row[3];
                }
                if (clip[3] <= 1e-3f) {
                    behind++;
                    continue;
                }
                for (j = 0; j < 2; j++) {
                    float n = clip[j] / clip[3];
                    if (n < lo[j]) lo[j] = n;
                    if (n > hi[j]) hi[j] = n;
                }
            }
            if (behind == 4)
                continue;
            if (behind) {
                sum += 1.0f;
                continue;
            }
            for (j = 0; j < 2; j++) {
                if (lo[j] < -1.0f) lo[j] = -1.0f;
                if (hi[j] > 1.0f) hi[j] = 1.0f;
            }
            if (hi[0] > lo[0] && hi[1] > lo[1])
                sum += (hi[0] - lo[0]) * (hi[1] - lo[1]) * 0.25f;
        }
    return eyes > 0 ? sum / (float)eyes : 0.0f;
}

static void glow_cover_count(const LightConstants *c, int count, int eyes)
{
    static struct { unsigned long n, lights, half; double sum, most; } gc;
    static float followed;
    float cover = count > 0 ? glow_cover(c, count, eyes) : 0.0f;

    /* Followed over about a second of passes, for the governor: whether
     * drawing the glows at half the size would pay (vr_core_shed_next). */
    followed += (cover - followed) * (1.0f / 60.0f);
    xbox_vr_set_glow_cover(followed);
    hf.dense = vr_dense_glows(hf.dense, cover);
    if (count <= 0)
        return;
    gc.n++;
    gc.lights += (unsigned long)count;
    gc.sum += cover;
    if (cover > gc.most)
        gc.most = cover;
    if (glows_half_wanted())
        gc.half++;
    if (gc.n >= 300) {
        fprintf(stderr, "[D3D8] lights: glows over %lu passes: %.2f of an eye's picture covered on average, "
                "%.2f at most; %.1f light(s) a pass; at half resolution in %lu\n", gc.n, gc.sum / (double)gc.n,
                gc.most, (double)gc.lights / (double)gc.n, gc.half);
        memset(&gc, 0, sizeof gc);
    }
}

int d3d8_lights_draw(const float view_rv[16], const float proj_rv[16], const float right[3],
                     const float up[3], const XboxD3D8Glow *lights, int count, int pools,
                     float pool_range, float pool_strength, float pool_max, int shadows,
                     int ao)
{
    static LightConstants c;
    RhiView *rtv, *depth;
    unsigned w, h;
    int layers, i, r, col, eyes, late;
    float title[16], vcv[16], pcv[16], k[48], m[16], zcut;

    if (!create() || ((!lights || count <= 0) && ao <= 0))
        return 0;
    if (!lights)
        count = 0;
    if (!d3d8_lights_target(&rtv, &depth, &w, &h, &layers, 0))
        return 0;
    if (count > MAX_LIGHTS)
        count = MAX_LIGHTS;
    /* One still queued (asked for twice in a frame) is drawn first. */
    d3d8_lights_flush("a second pass");

    /* The title's clip = P V p, as column vectors: its row-vector matrices
     * turned over. */
    for (r = 0; r < 4; r++)
        for (col = 0; col < 4; col++) {
            vcv[r * 4 + col] = view_rv[col * 4 + r];
            pcv[r * 4 + col] = proj_rv[col * 4 + r];
        }
    mat_mul(title, pcv, vcv);
    memset(&c, 0, sizeof c);
    /* Each eye's: K (the title's clip into the eye's) times the title's. */
    eyes = layers > 1 && vr_core_eye_clip(pcv, VR_EYES_WORLD, NULL, k);
    for (i = 0; i < 2; i++) {
        if (eyes)
            mat_mul(m, k + i * 16, title);
        else
            memcpy(m, title, sizeof m);
        if (!eye_setup(&c, i, m))
            return 0;
    }
    c.screen[0] = (float)w;
    c.screen[1] = (float)h;
    c.screen[2] = 1.0f / (float)w;
    c.screen[3] = 1.0f / (float)h;
    memcpy(c.cam_r, right, 3 * sizeof(float));
    memcpy(c.cam_u, up, 3 * sizeof(float));
    c.counts[0] = (float)count;
    c.counts[1] = pool_range;
    c.counts[2] = pool_strength;
    c.counts[3] = pool_max > 0.0f ? pool_max : 1e30f;
    /* Shadows: eight steps, each pixel's a little along from its
     * neighbours' (twelve even ones cost half as much again and banded as
     * much); an occluder up to 0.6 units deep; starting 4 cm off the
     * surface. Units are the title's (TimeSplitters 2: a metre). */
    c.opts[0] = (float)(shadows > 2 ? 2 : shadows < 0 ? 0 : shadows);   /* 2: shown in red */
    c.opts[1] = 8.0f;
    c.opts[2] = 0.6f;
    c.opts[3] = 0.04f;
    /* Ambient occlusion: LOW four samples, HIGH eight; within 0.45 units
     * (TimeSplitters 2: a metre is one). */
    c.ao[0] = ao >= 2 ? 0.75f : 0.6f;
    c.ao[1] = 0.45f;
    c.ao[2] = ao >= 2 ? 8.0f : 4.0f;
    c.ao[3] = 0.0f;
    /* Where they are worked out. On a headset, at full resolution over both
     * eyes, the two cost 4 ms of the GPU's 8 a frame (Chicago: 8 ms with
     * them, 3.5-4 without). So: no ambient occlusion further than 30
     * of its radii away (13 m: under two pixels there), fading over the
     * last 8; and in an eye's picture, whole only in the middle and none
     * towards the edges, where the lens shows the picture small or not at
     * all (the corners) -- LOW out to 0.6 of the way and gone by 0.9, HIGH
     * 0.8 and 1.0; shadows are cast out to where the occlusion ends. A flat
     * screen's picture is all middle. */
    c.fov[0] = !eyes ? 1e9f : ao >= 2 ? 0.8f : 0.6f;
    c.fov[1] = !eyes ? 1.0f : ao >= 2 ? 0.2f : 0.3f;
    if (eyes && ao <= 0) {
        c.fov[0] = 0.75f;               /* shadows alone: all but the corners */
        c.fov[1] = 0.2f;
    }
    c.fov[2] = c.ao[1] * 30.0f;
    c.fov[3] = c.ao[1] * 8.0f;
    for (i = 0; i < count; i++) {
        memcpy(c.a[i], lights[i].pos, 3 * sizeof(float));
        c.a[i][3] = lights[i].radius;
        memcpy(c.b[i], lights[i].rgb, 3 * sizeof(float));
        c.b[i][3] = lights[i].glow;
        c.c[i][0] = lights[i].pool;
        c.c[i][1] = lights[i].pool_gain;
    }
    /* Late, what is nearer than the world's near plane -- the gun's slice
     * and the HUD's 2D, both drawn before the pass now -- is left alone:
     * depths under the world's at 1.02 times its near plane (z = a w + b
     * is 0 at the near plane, so a (1 - 1/1.02) there), as the laser tells
     * the gun from the world (vr_core_beam_depth). Only with a near plane
     * to go by (a > 0, b < 0); else drawn here, as before. */
    zcut = 0.0f;
    for (i = 0; i < 2; i++) {
        float a = c.eye_z[i][0], b = c.eye_z[i][1];
        float z = a > 0.0f && b < 0.0f ? a * (1.0f - 1.0f / 1.02f) : 0.0f;
        if (!i || z < zcut)
            zcut = z;
    }
    late = late_wanted() && zcut > 0.0f;
    c.ao[3] = late ? zcut : 0.0f;
    if (late) {
        static int show = -1, said;
        if (show < 0) {
            const char *v = getenv("RECOMP_D3D8_LIGHTS_ZCUT_SHOW");     /* research */
            show = v && *v && strcmp(v, "0") != 0;
        }
        c.eye_z[0][3] = show ? 1.0f : 0.0f;
        if (!said++)
            fprintf(stderr, "[D3D8] lights: drawn late; depths under %.6f (the world's at 1.02 times its "
                    "near plane) are left alone%s\n", (double)zcut, show ? ", shown magenta" : "");
    }
    glow_cover_count(&c, count, layers > 1 ? 2 : 1);
    memcpy(&q.c, &c, sizeof c);
    q.count = count;
    q.ao = ao;
    q.pools = count > 0 && pools && pool_range > 0.0f && pool_strength > 0.0f;
    q.w = w;
    q.h = h;
    q.layers = layers;
    q.queued = 1;
    if (!late)
        d3d8_lights_flush(NULL);
    return 1;
}
