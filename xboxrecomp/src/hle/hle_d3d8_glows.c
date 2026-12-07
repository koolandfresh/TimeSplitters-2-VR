/*
 * hle_d3d8_glows.c -- soft glows drawn as 3D geometry, for a title's lights.
 *
 * A title's light glows are flat sprites it projects to the screen itself.
 * In VR such a sprite has to be guessed back into the world for each eye,
 * and TimeSplitters 2's never came out right: right near a lamp, then
 * following the head. xbox_D3D8DrawGlows draws a glow for each light at its
 * point in the world instead, as a fan of triangles facing the camera, its
 * colour bright at the middle and nothing at the rim (additive), with no
 * texture: geometry like the world's, through the title's own view and
 * projection, so the renderer puts it into each eye as it puts the world,
 * tested against the world's depth and writing none.
 *
 * Everything it sets on the device it sets back after: the title's D3D
 * keeps its own copy of what it last set and would not set it again.
 * Nothing is drawn while draws are deferred for a recording (the state read
 * here would not be the state the draw met).
 */
#include "platform/xbox_winnt.h"
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "d3d8_xbox.h"
#include "d3d8_internal.h"
#include "d3d8_combiners.h"
#include "hle_d3d8_record.h"
#include "xbox_vr.h"


#define GLOW_SEGMENTS 16

typedef struct { float x, y, z; DWORD c; } GlowVertex;

/* a (4x4, row-major) inverted into out; 0 if it has none. */
static int m4_invert(const float *a, float *out)
{
    float inv[16], det;
    int i;

    inv[0] = a[5] * a[10] * a[15] - a[5] * a[11] * a[14] - a[9] * a[6] * a[15] + a[9] * a[7] * a[14] + a[13] * a[6] * a[11] - a[13] * a[7] * a[10];
    inv[4] = -a[4] * a[10] * a[15] + a[4] * a[11] * a[14] + a[8] * a[6] * a[15] - a[8] * a[7] * a[14] - a[12] * a[6] * a[11] + a[12] * a[7] * a[10];
    inv[8] = a[4] * a[9] * a[15] - a[4] * a[11] * a[13] - a[8] * a[5] * a[15] + a[8] * a[7] * a[13] + a[12] * a[5] * a[11] - a[12] * a[7] * a[9];
    inv[12] = -a[4] * a[9] * a[14] + a[4] * a[10] * a[13] + a[8] * a[5] * a[14] - a[8] * a[6] * a[13] - a[12] * a[5] * a[10] + a[12] * a[6] * a[9];
    inv[1] = -a[1] * a[10] * a[15] + a[1] * a[11] * a[14] + a[9] * a[2] * a[15] - a[9] * a[3] * a[14] - a[13] * a[2] * a[11] + a[13] * a[3] * a[10];
    inv[5] = a[0] * a[10] * a[15] - a[0] * a[11] * a[14] - a[8] * a[2] * a[15] + a[8] * a[3] * a[14] + a[12] * a[2] * a[11] - a[12] * a[3] * a[10];
    inv[9] = -a[0] * a[9] * a[15] + a[0] * a[11] * a[13] + a[8] * a[1] * a[15] - a[8] * a[3] * a[13] - a[12] * a[1] * a[11] + a[12] * a[3] * a[9];
    inv[13] = a[0] * a[9] * a[14] - a[0] * a[10] * a[13] - a[8] * a[1] * a[14] + a[8] * a[2] * a[13] + a[12] * a[1] * a[10] - a[12] * a[2] * a[9];
    inv[2] = a[1] * a[6] * a[15] - a[1] * a[7] * a[14] - a[5] * a[2] * a[15] + a[5] * a[3] * a[14] + a[13] * a[2] * a[7] - a[13] * a[3] * a[6];
    inv[6] = -a[0] * a[6] * a[15] + a[0] * a[7] * a[14] + a[4] * a[2] * a[15] - a[4] * a[3] * a[14] - a[12] * a[2] * a[7] + a[12] * a[3] * a[6];
    inv[10] = a[0] * a[5] * a[15] - a[0] * a[7] * a[13] - a[4] * a[1] * a[15] + a[4] * a[3] * a[13] + a[12] * a[1] * a[7] - a[12] * a[3] * a[5];
    inv[14] = -a[0] * a[5] * a[14] + a[0] * a[6] * a[13] + a[4] * a[1] * a[14] - a[4] * a[2] * a[13] - a[12] * a[1] * a[6] + a[12] * a[2] * a[5];
    inv[3] = -a[1] * a[6] * a[11] + a[1] * a[7] * a[10] + a[5] * a[2] * a[11] - a[5] * a[3] * a[10] - a[9] * a[2] * a[7] + a[9] * a[3] * a[6];
    inv[7] = a[0] * a[6] * a[11] - a[0] * a[7] * a[10] - a[4] * a[2] * a[11] + a[4] * a[3] * a[10] + a[8] * a[2] * a[7] - a[8] * a[3] * a[6];
    inv[11] = -a[0] * a[5] * a[11] + a[0] * a[7] * a[9] + a[4] * a[1] * a[11] - a[4] * a[3] * a[9] - a[8] * a[1] * a[7] + a[8] * a[3] * a[5];
    inv[15] = a[0] * a[5] * a[10] - a[0] * a[6] * a[9] - a[4] * a[1] * a[10] + a[4] * a[2] * a[9] + a[8] * a[1] * a[6] - a[8] * a[2] * a[5];
    det = a[0] * inv[0] + a[1] * inv[4] + a[2] * inv[8] + a[3] * inv[12];
    if (fabsf(det) < 1e-12f)
        return 0;
    det = 1.0f / det;
    for (i = 0; i < 16; i++)
        out[i] = inv[i] * det;
    return 1;
}

static void m4_mul(const float *a, const float *b, float *out)
{
    int r, c, k;

    for (r = 0; r < 4; r++)
        for (c = 0; c < 4; c++) {
            float s = 0.0f;
            for (k = 0; k < 4; k++)
                s += a[r * 4 + k] * b[k * 4 + c];
            out[r * 4 + c] = s;
        }
}

static DWORD glow_colour(const float rgb[3], float k)
{
    int c[3], i;

    for (i = 0; i < 3; i++) {
        float v = rgb[i] * k;
        c[i] = v <= 0.0f ? 0 : v >= 1.0f ? 255 : (int)(v * 255.0f + 0.5f);
    }
    return 0xFF000000u | ((DWORD)c[0] << 16) | ((DWORD)c[1] << 8) | (DWORD)c[2];
}

static const D3DRENDERSTATETYPE k_states[] = {
    D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ZFUNC, D3DRS_ALPHABLENDENABLE,
    D3DRS_SRCBLEND, D3DRS_DESTBLEND, D3DRS_CULLMODE, D3DRS_LIGHTING,
    D3DRS_FOGENABLE, D3DRS_ALPHATESTENABLE, D3DRS_COLORWRITEENABLE,
};
#define N_STATES ((int)(sizeof k_states / sizeof k_states[0]))

/*
 * view_proj: the title's view x projection for the world, row vectors
 * (clip = (world, 1) view_proj), as it projects its lights with.
 * proj: its projection alone, in the shader's rows (clip = proj (view, 1)),
 * as its world programs read it. The glows are drawn with world = 1,
 * view = view_proj proj^-1 and projection = proj, so clip is exactly the
 * title's own and the renderer finds the world's projection in the draw.
 */
static void draw_glows(const float view_proj[16], const float proj[16],
                       const XboxD3D8Glow *glows, int count)
{
    static GlowVertex verts[64 * GLOW_SEGMENTS * 3 * 2];
    IDirect3DDevice8 *dev = d3d8_GetDevice();
    float p_rv[16], view[16], right[3], up[3], cam[3];
    D3DMATRIX keep_t[3], ident;
    DWORD keep_rs[N_STATES], keep_tss[2][4], keep_vs, keep_ps;
    IDirect3DBaseTexture8 *keep_tex;
    const DWORD *rs;
    int i, k, n = 0, r, c;

    static int said, skipped, nodepth = -1;

    if (nodepth < 0) {
        const char *v = getenv("RECOMP_HLE_D3D8_GLOWS_NODEPTH");   /* research: drawn over everything */
        nodepth = v && *v && strcmp(v, "0") != 0;
    }
    if (!dev || !glows || (count <= 0 && !xbox_vr_ao()) || hle_d3d8_defer_hle()) {
        if (!skipped++)
            fprintf(stderr, "[HLE-D3D8] own glows: not drawn (device %p, %d glows, deferred %d)\n",
                    (void *)dev, count, hle_d3d8_defer_hle());
        return;
    }
    if (count > 64)
        count = 64;
    for (r = 0; r < 4; r++)
        for (c = 0; c < 4; c++)
            p_rv[r * 4 + c] = proj[c * 4 + r];
    {
        /* The view, from view_proj's columns: x and y are the view's axes
         * scaled by the projection's (no skew, as the title's), w is minus
         * its z axis (w = -z), and its own z column is left alone -- a
         * title's view_proj may carry its depth in the depth buffer's units
         * (TimeSplitters 2's: z near 16.7 million), which would put every
         * glow past the far plane. The depth is then the world's own
         * projection's, as the scene's. */
        const float *m = view_proj;
        float sx = sqrtf(m[0] * m[0] + m[4] * m[4] + m[8] * m[8]);
        float sy = sqrtf(m[1] * m[1] + m[5] * m[5] + m[9] * m[9]);
        float sw = sqrtf(m[3] * m[3] + m[7] * m[7] + m[11] * m[11]);
        if (sx < 1e-6f || sy < 1e-6f || sw < 1e-6f)
            return;
        for (r = 0; r < 3; r++) {
            view[r * 4 + 0] = m[r * 4 + 0] / sx;
            view[r * 4 + 1] = m[r * 4 + 1] / sy;
            view[r * 4 + 2] = -m[r * 4 + 3] / sw;
            view[r * 4 + 3] = 0.0f;
        }
        view[12] = m[12] / sx;
        view[13] = m[13] / sy;
        view[14] = -m[15] / sw;
        view[15] = 1.0f;
    }
    /* The view's axes in the world (its columns) and where it is. */
    for (k = 0; k < 3; k++) {
        right[k] = view[k * 4 + 0];
        up[k] = view[k * 4 + 1];
    }
    {
        float lr = sqrtf(right[0] * right[0] + right[1] * right[1] + right[2] * right[2]);
        float lu = sqrtf(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
        if (lr < 1e-6f || lu < 1e-6f)
            return;
        for (k = 0; k < 3; k++) {
            right[k] /= lr;
            up[k] /= lu;
        }
    }
    for (k = 0; k < 3; k++)
        cam[k] = -(view[12] * view[k * 4 + 0] + view[13] * view[k * 4 + 1] + view[14] * view[k * 4 + 2]);

    for (i = 0; i < count; i++) {
        const XboxD3D8Glow *g = &glows[i];
        float d[3], dist, pull, mid[3], rad = g->radius;
        DWORD hot, rim = 0xFF000000u, core;
        int pass;

        if (!(rad > 0.0f) || !(g->glow > 0.0f))
            continue;
        for (k = 0; k < 3; k++)
            d[k] = cam[k] - g->pos[k];
        dist = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (dist < 1e-4f)
            continue;
        /* In front of its lamp by its radius (at most 0.3 of the way): the
         * lamp's own shade or wall would otherwise cut it in half. */
        pull = rad < 0.3f * dist ? rad : 0.3f * dist;
        for (k = 0; k < 3; k++)
            mid[k] = g->pos[k] + d[k] / dist * pull;
        hot = glow_colour(g->rgb, 0.85f);
        core = glow_colour(g->rgb, 1.0f);
        /* Two fans: the wide glow, and a small bright core. */
        for (pass = 0; pass < 2; pass++) {
            float rr = pass ? rad * 0.18f : rad;
            DWORD mc = pass ? core : hot;
            for (k = 0; k < GLOW_SEGMENTS; k++) {
                float a0 = 6.2831853f * (float)k / GLOW_SEGMENTS;
                float a1 = 6.2831853f * (float)(k + 1) / GLOW_SEGMENTS;
                float c0 = cosf(a0) * rr, s0 = sinf(a0) * rr, c1 = cosf(a1) * rr, s1 = sinf(a1) * rr;
                GlowVertex *v = &verts[n];
                v[0].x = mid[0]; v[0].y = mid[1]; v[0].z = mid[2]; v[0].c = mc;
                v[1].x = mid[0] + c0 * right[0] + s0 * up[0];
                v[1].y = mid[1] + c0 * right[1] + s0 * up[1];
                v[1].z = mid[2] + c0 * right[2] + s0 * up[2];
                v[1].c = rim;
                v[2].x = mid[0] + c1 * right[0] + s1 * up[0];
                v[2].y = mid[1] + c1 * right[1] + s1 * up[1];
                v[2].z = mid[2] + c1 * right[2] + s1 * up[2];
                v[2].c = rim;
                n += 3;
            }
        }
    }
    {
        /* RECOMP_HLE_D3D8_GLOWS_LOG=n (research): every n-th call, each
         * glow's place on the title's screen (pixels of 640x480) and radius
         * there, through the matrices drawn with. */
        static int every = -1;
        static unsigned long calls;
        if (every < 0) {
            const char *v = getenv("RECOMP_HLE_D3D8_GLOWS_LOG");
            every = v && *v ? atoi(v) : 0;
        }
        if (every > 0 && ++calls % (unsigned long)every == 0)
            for (i = 0; i < count; i++) {
                float vv[4] = { 0, 0, 0, 0 }, cc[4] = { 0, 0, 0, 0 }, gp[4];
                int q, j;
                gp[0] = glows[i].pos[0]; gp[1] = glows[i].pos[1]; gp[2] = glows[i].pos[2]; gp[3] = 1.0f;
                for (q = 0; q < 4; q++)
                    for (j = 0; j < 4; j++)
                        vv[q] += gp[j] * view[j * 4 + q];
                for (q = 0; q < 4; q++)
                    for (j = 0; j < 4; j++)
                        cc[q] += vv[j] * p_rv[j * 4 + q];
                if (cc[3] > 0.01f)
                    fprintf(stderr, "[HLE-D3D8] glow call %lu #%d at %.1f %.1f r %.1f z %.4f\n", calls, i,
                            (double)(320.0f + 320.0f * cc[0] / cc[3]), (double)(240.0f - 240.0f * cc[1] / cc[3]),
                            (double)(320.0f * glows[i].radius * p_rv[0] / cc[3]), (double)(cc[2] / cc[3]));
            }
    }
    {
        /* The renderer's own pass where it can (d3d8_lights.c): soft glows,
         * and pools of light with LIGHT POOLS. RECOMP_HLE_D3D8_LIGHTS=0 keeps
         * the plain glows below; RECOMP_HLE_D3D8_LIGHT_POOLS=1 turns the
         * pools on without a headset, RECOMP_HLE_D3D8_POOL_RANGE (times a
         * glow's radius), _POOL_MAX (world units) and _POOL_STRENGTH tune
         * them (research). The range is capped: Siberia's floodlights have
         * glows 8 units across, and their pools lit whole rooms white. */
        static int pass = -1, pools_test, shadows_test;
        static float range = 1.0f, strength = 0.35f, most = 4.0f;
        if (pass < 0) {
            const char *v = getenv("RECOMP_HLE_D3D8_LIGHTS");
            pass = !(v && *v && strcmp(v, "0") == 0);
            v = getenv("RECOMP_HLE_D3D8_LIGHT_POOLS");
            pools_test = v && *v && strcmp(v, "0") != 0;
            v = getenv("RECOMP_HLE_D3D8_LIGHT_SHADOWS");     /* research, without a headset */
            shadows_test = v && *v ? atoi(v) : 0;           /* 2: shadows shown in red */
            v = getenv("RECOMP_HLE_D3D8_POOL_RANGE");
            if (v && *v)
                range = (float)atof(v);
            v = getenv("RECOMP_HLE_D3D8_POOL_STRENGTH");
            if (v && *v)
                strength = (float)atof(v);
            v = getenv("RECOMP_HLE_D3D8_POOL_MAX");
            if (v && *v)
                most = (float)atof(v);
        }
        if (pass && !nodepth &&
            d3d8_lights_draw(view, p_rv, right, up, glows, count,
                             xbox_vr_light_pools() || pools_test, range, strength, most,
                             shadows_test ? shadows_test : xbox_vr_light_shadows(), xbox_vr_ao()))
            return;
    }
    /* No lamp's glow to draw (none in view, or only a muzzle flash's light,
     * which has no glow). Before, this returned ahead of the pass above too,
     * so ambient occlusion and a flash's pool came and went with lamps. */
    if (!n)
        return;
    /* What is set now, to set back after. */
    rs = d3d8_GetRenderStates();
    if (!rs)
        return;
    for (i = 0; i < N_STATES; i++)
        keep_rs[i] = rs[k_states[i]];
    for (i = 0; i < 2; i++) {
        const DWORD *t = d3d8_GetTSS((DWORD)i);
        keep_tss[i][0] = t ? t[D3DTSS_COLOROP] : 0;
        keep_tss[i][1] = t ? t[D3DTSS_COLORARG1] : 0;
        keep_tss[i][2] = t ? t[D3DTSS_ALPHAOP] : 0;
        keep_tss[i][3] = t ? t[D3DTSS_ALPHAARG1] : 0;
    }
    keep_t[0] = *d3d8_GetTransform(D3DTS_WORLD);
    keep_t[1] = *d3d8_GetTransform(D3DTS_VIEW);
    keep_t[2] = *d3d8_GetTransform(D3DTS_PROJECTION);
    keep_vs = d3d8_GetVertexShader();
    keep_ps = d3d8_combiners_get_pixel_shader();
    keep_tex = d3d8_GetStageTexture(0);

    memset(&ident, 0, sizeof ident);
    ident._11 = ident._22 = ident._33 = ident._44 = 1.0f;
    host_combiners_set_pixel_shader(0);
    host_SetVertexShader(dev, D3DFVF_XYZ | D3DFVF_DIFFUSE);
    host_SetTexture(dev, 0, NULL);
    host_SetTextureStageState(dev, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    host_SetTextureStageState(dev, 0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    host_SetTextureStageState(dev, 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    host_SetTextureStageState(dev, 0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    host_SetTextureStageState(dev, 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    host_SetTextureStageState(dev, 1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    host_SetTransform(dev, D3DTS_WORLD, &ident);
    host_SetTransform(dev, D3DTS_VIEW, (const D3DMATRIX *)view);
    host_SetTransform(dev, D3DTS_PROJECTION, (const D3DMATRIX *)p_rv);
    host_SetRenderState(dev, D3DRS_ZENABLE, keep_rs[0] ? keep_rs[0] : 1);
    host_SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
    host_SetRenderState(dev, D3DRS_ZFUNC, nodepth ? D3DCMP_ALWAYS : D3DCMP_LESSEQUAL);
    host_SetRenderState(dev, D3DRS_ALPHABLENDENABLE, TRUE);
    host_SetRenderState(dev, D3DRS_SRCBLEND, D3DBLEND_ONE);
    host_SetRenderState(dev, D3DRS_DESTBLEND, D3DBLEND_ONE);
    host_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
    host_SetRenderState(dev, D3DRS_LIGHTING, FALSE);
    host_SetRenderState(dev, D3DRS_FOGENABLE, FALSE);
    host_SetRenderState(dev, D3DRS_ALPHATESTENABLE, FALSE);
    host_SetRenderState(dev, D3DRS_COLORWRITEENABLE, 0x0F);

    {
        HRESULT hr = host_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, (UINT)(n / 3), verts, sizeof(GlowVertex));
        if (!said++)
            fprintf(stderr, "[HLE-D3D8] own glows: first drawn, %d glow(s), %d triangles, hr %08lX\n",
                    count, n / 3, (unsigned long)hr);
    }

    for (i = 0; i < N_STATES; i++)
        host_SetRenderState(dev, k_states[i], keep_rs[i]);
    for (i = 0; i < 2; i++) {
        host_SetTextureStageState(dev, (DWORD)i, D3DTSS_COLOROP, keep_tss[i][0]);
        host_SetTextureStageState(dev, (DWORD)i, D3DTSS_COLORARG1, keep_tss[i][1]);
        host_SetTextureStageState(dev, (DWORD)i, D3DTSS_ALPHAOP, keep_tss[i][2]);
        host_SetTextureStageState(dev, (DWORD)i, D3DTSS_ALPHAARG1, keep_tss[i][3]);
    }
    host_SetTransform(dev, D3DTS_WORLD, &keep_t[0]);
    host_SetTransform(dev, D3DTS_VIEW, &keep_t[1]);
    host_SetTransform(dev, D3DTS_PROJECTION, &keep_t[2]);
    host_SetTexture(dev, 0, keep_tex);
    host_SetVertexShader(dev, keep_vs);
    host_combiners_set_pixel_shader(keep_ps);
}

/* Heat haze drawn by the renderer (d3d8_haze.c), from the title's matrices
 * as xbox_D3D8DrawGlows takes them: its view worked out of view_proj the
 * same way (x and y the view's axes scaled by the projection's, w minus its
 * z, its own z column left for the projection's), the projection turned
 * into rows. Nothing is drawn while draws are deferred for a recording. */
static int draw_haze(const float view_proj[16], const float proj[16], const XboxD3D8Haze *haze,
                     int count)
{
    const float *m = view_proj;
    float p_rv[16], view[16], right[3], up[3], sx, sy, sw, lr, lu;
    int r, c, k;

    if (!view_proj || !proj || !haze || count <= 0 || hle_d3d8_defer_hle())
        return 0;
    for (r = 0; r < 4; r++)
        for (c = 0; c < 4; c++)
            p_rv[r * 4 + c] = proj[c * 4 + r];
    sx = sqrtf(m[0] * m[0] + m[4] * m[4] + m[8] * m[8]);
    sy = sqrtf(m[1] * m[1] + m[5] * m[5] + m[9] * m[9]);
    sw = sqrtf(m[3] * m[3] + m[7] * m[7] + m[11] * m[11]);
    if (sx < 1e-6f || sy < 1e-6f || sw < 1e-6f)
        return 0;
    for (r = 0; r < 3; r++) {
        view[r * 4 + 0] = m[r * 4 + 0] / sx;
        view[r * 4 + 1] = m[r * 4 + 1] / sy;
        view[r * 4 + 2] = -m[r * 4 + 3] / sw;
        view[r * 4 + 3] = 0.0f;
    }
    view[12] = m[12] / sx;
    view[13] = m[13] / sy;
    view[14] = -m[15] / sw;
    view[15] = 1.0f;
    for (k = 0; k < 3; k++) {
        right[k] = view[k * 4 + 0];
        up[k] = view[k * 4 + 1];
    }
    lr = sqrtf(right[0] * right[0] + right[1] * right[1] + right[2] * right[2]);
    lu = sqrtf(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
    if (lr < 1e-6f || lu < 1e-6f)
        return 0;
    for (k = 0; k < 3; k++) {
        right[k] /= lr;
        up[k] /= lu;
    }
    if (!d3d8_haze_draw(view, p_rv, right, up, haze, count)) {
        static int said;
        if (!said++)
            fprintf(stderr, "[HLE-D3D8] haze: not drawn (no sampleable depth, not drawing to the "
                    "screen, or its shaders failed), %d hot spot(s): the title's own instead\n", count);
        return 0;
    }
    return 1;
}

/* The device thread (hle_d3d8_record.c): the glows and the haze are drawn on
 * the title's thread, between the draws before them and after, once the
 * thread has run the ones before. Once a frame each. */
void xbox_D3D8DrawGlows(const float view_proj[16], const float proj[16],
                        const XboxD3D8Glow *glows, int count)
{
    DWORD was = hle_d3d8_device_begin("the glows");

    draw_glows(view_proj, proj, glows, count);
    hle_d3d8_device_end(was);
}

int xbox_D3D8DrawHaze(const float view_proj[16], const float proj[16], const XboxD3D8Haze *haze,
                      int count)
{
    DWORD was = hle_d3d8_device_begin("the heat haze");
    int drawn = draw_haze(view_proj, proj, haze, count);

    hle_d3d8_device_end(was);
    return drawn;
}
