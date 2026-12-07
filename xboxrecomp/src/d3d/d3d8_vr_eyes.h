/*
 * d3d8_vr_eyes.h -- a headset's two eyes in one pass (src/vr, multiview).
 *
 * In VR on Vulkan the scene is a two-layer image drawn with multiview: every
 * draw reaches both layers at once, and its vertex stage is told which eye
 * it is drawing by its view index (SV_ViewID, SPIR-V's ViewIndex, which is 0
 * outside multiview). Both vertex generators (d3d8_vsh.c for programs,
 * d3d8_shaders.c for fixed function) end with the same step: the clip
 * position the title's own transform produced is carried into the eye's
 * clip space by a 4x4 matrix per eye, from a constant buffer the device
 * fills per draw (d3d8_device.c, "VR"):
 *
 *   clip_eye = K[eye] * clip      K's rows 0-3 for the left eye, 4-7 the right
 *
 * enable.x 0 leaves the position as it was, and a buffer nobody bound reads
 * as zeros (the Vulkan RHI's zero buffer), so without VR nothing changes.
 * Only a SPIR-V compile sees any of it (__spirv__ is DXC's macro): D3D11
 * compiles the generators' output as before.
 */
#ifndef D3D8_VR_EYES_H
#define D3D8_VR_EYES_H

/* Vertex b4: b0-b3 are the programs' and fixed function's, b7 the
 * renderer's own passes (clears, copies, the overlay). */
#define D3D8_VR_EYES_SLOT 4

/* Three views: the two eyes, and a gun's scope (src/vr, "the scope"),
 * drawn into the scene's third layer. Its rows are zero while no scope is
 * up, which puts every vertex at w = 0, so that view draws nothing. */
#define D3D8_VR_VIEWS 3

/* The scope's view is drawn into the top-left corner of its layer, this
 * part of it each way (vr_core.c eye_projection), and clipped to it
 * (vr_eye_cull: four clip distances, the scope's view only): the lens
 * shows a few hundred pixels, and a whole eye's worth was being drawn. */

typedef struct {
    float k[12][4];         /* rows: 0-3 the left eye's, 4-7 the right's, 8-11 the scope's */
    float enable[4];        /* x: 1 to apply; y: the scope's corner (below) */
    float copy[4];          /* a heat haze (below): x, y the whole screen's extent in its
                             * copy's coordinates (1, or texels for a linear texture);
                             * z the stages (bits) that read the copy's two-eye image */
} D3D8VrEyes;               /* 224 bytes, a multiple of 16 */

/* A heat haze: a draw that bends a copy of the screen over part of it. In
 * VR the copy a haze reads holds both eyes side by side (left | right,
 * d3d8_screencopy.c), and each vertex's coordinate into it is moved to
 * where that vertex lands in its own eye (vr_copy_tc), the title's own
 * bend kept: each eye bends its own picture of what is behind the haze,
 * so the haze sits at the depth of what it shows. Stage n reads texture
 * coordinate n in both pixel generators. */

#define D3D8_VR_EYES_HLSL \
    "#ifdef __spirv__\n" \
    "cbuffer VR_Eyes : register(b4) {\n" \
    "    float4 vrEyeK[12];\n" \
    "    float4 vrEyeEnable;\n" \
    "    float4 vrCopy;\n" \
    "};\n" \
    "float4 vr_eye_clip(float4 p, uint view) {\n" \
    "    if (vrEyeEnable.x == 0) return p;\n" \
    "    uint b = min(view, 2u) * 4u;\n" \
    "    float4 r0 = vrEyeK[b], r1 = vrEyeK[b + 1u], r2 = vrEyeK[b + 2u], r3 = vrEyeK[b + 3u];\n" \
    "    return float4(dot(r0, p), dot(r1, p), dot(r2, p), dot(r3, p));\n" \
    "}\n" \
    "float4 vr_eye_cull(float4 c, uint view) {\n" \
    "    if (vrEyeEnable.x == 0 || view < 2u || vrEyeEnable.y <= 0) return float4(1, 1, 1, 1);\n" \
    "    float e = 2.0 * vrEyeEnable.y - 1.0;\n" \
    "    return float4(c.x + c.w, e * c.w - c.x, c.w - c.y, c.y + e * c.w);\n" \
    "}\n" \
    "float4 vr_copy_tc(float4 t, uint stage, float4 g, float4 e, uint view) {\n" \
    "    if (vrEyeEnable.x == 0 || (((uint)vrCopy.z >> stage) & 1u) == 0u || g.w == 0 || e.w <= 0)\n" \
    "        return t;\n" \
    "    float2 f = t.xy / vrCopy.xy;\n" \
    "    f += float2(e.x / e.w - g.x / g.w, g.y / g.w - e.y / e.w) * 0.5;\n" \
    "    f.x = f.x * 0.5 + 0.5 * (float)min(view, 1u);\n" \
    "    t.xy = f * vrCopy.xy;\n" \
    "    return t;\n" \
    "}\n" \
    "#endif\n"

/* The entry point's extra parameter, after its last one. */
#define D3D8_VR_EYES_MAIN_ARG \
    "\n#ifdef __spirv__\n    , uint vrView : SV_ViewID, out float4 vrCull : SV_ClipDistance0\n#endif\n"

#endif
