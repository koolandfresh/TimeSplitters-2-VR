/*
 * vr_eye_memo -- the eyes' matrices kept from one draw to the next are the
 * ones the draw would have worked out.
 *
 * src/vr/vr_core.c keeps the matrices of the last few world draws
 * (eye_k_3d) and answers a draw that asks with the same projection, eyes,
 * camera and scope from what it kept. This drives the core as a headset's
 * runtime and a title do -- views, hands, camera, scope, sights, the
 * world's scale, six projections of both handednesses -- and asks for a
 * draw's matrices 40,000 times, two ways:
 *
 *   checked   each kept answer is also worked out, and the core compares
 *             the two and the view space's handedness with them
 *             (RECOMP_VR_EYE_MEMO=check): none may differ
 *   twice     each draw asked with the keeping on and then off, each after a
 *             draw of the other handedness: the same bytes both times, and
 *             the same for an eye's view matrix and a piece of the HUD made
 *             after each (the view matrix is made with the handedness the
 *             world's draw leaves behind, which a kept answer has to leave too)
 *
 * and expects most draws to have been answered from what was kept, since
 * most leave everything as the draw before had it.
 *
 * `vr_eye_memo_test time` says what a draw's matrices cost each way on
 * this machine, over two million draws through one projection (by hand:
 * not a test, and a headset's cores are several times slower).
 *
 * No game, no headset, no renderer: the core alone.
 */
#include <math.h>
#include <time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vr_internal.h"

static void put_env(const char *name, const char *value)
{
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

static uint32_t g_seed = 0x2545F491u;
static uint32_t rnd(void)
{
    g_seed ^= g_seed << 13;
    g_seed ^= g_seed >> 17;
    g_seed ^= g_seed << 5;
    return g_seed;
}
static double rnd1(void) { return (double)(rnd() & 0xFFFFFF) / (double)0x1000000; }   /* 0..1 */

/* A perspective projection's rows as a title uploads them: x, y, z, w,
 * each a dp4 with the view-space position. `lh`: w = +z, else w = -z. */
static void projection(float *r, double fov_deg, double aspect, double zn, double zf, int lh)
{
    double f = 1.0 / tan(fov_deg * 0.5 * 3.14159265358979 / 180.0), s = lh ? 1.0 : -1.0;

    memset(r, 0, 16 * sizeof(float));
    r[0] = (float)(f / aspect);
    r[5] = (float)f;
    r[10] = (float)(s * zf / (zf - zn));
    r[11] = (float)(-zn * zf / (zf - zn));
    r[14] = (float)s;
}

static VrQ q_yaw_pitch(double yaw, double pitch)
{
    VrQ a = q_axis_angle(v3(0, 1, 0), yaw), b = q_axis_angle(v3(1, 0, 0), pitch);
    return q_norm(q_mul(a, b));
}

static double g_hand_yaw;        /* the hands turned, the head still */
static int    g_hand_far;        /* ... and held out, where the scope's lens is as small as it gets */
static double g_tan_up = 1.0;    /* one tangent by itself */

static void views(VrViews *v, double yaw, double pitch, double x, double y, double fov_tan)
{
    int e;

    memset(v, 0, sizeof *v);
    v->valid = 1;
    v->head.q = q_yaw_pitch(yaw, pitch);
    v->head.p = v3(x, y, 0.1);
    for (e = 0; e < 2; e++) {
        v->eye[e].q = v->head.q;
        v->eye[e].p = v3_add(v->head.p, q_rotate(v->head.q, v3(e ? 0.032 : -0.032, 0.0, 0.0)));
        v->tan_l[e] = -(e ? fov_tan * 0.8 : fov_tan);
        v->tan_r[e] = e ? fov_tan : fov_tan * 0.8;
        v->tan_u[e] = fov_tan * 0.9 * g_tan_up;
        v->tan_d[e] = -fov_tan * 1.1;
        v->grip[e].q = q_yaw_pitch(yaw + g_hand_yaw + 0.2 * (e ? 1 : -1), pitch - 0.3);
        v->grip[e].p = g_hand_far ? v3_add(v->head.p, v3(e ? 0.2 : -0.2, -0.3, -2.0))
                                  : v3_add(v->head.p, v3(e ? 0.2 : -0.2, -0.3 + g_hand_yaw * 0.1, -0.35));
        v->aim[e] = v->grip[e];
        v->hand_valid[e] = 1;
    }
}

static int check_quest_views(void)
{
    VrViews v;
    VrScopeView lens;
    views(&v, 0, 0, 0, 1.6, 1.1);
    vr_core_set_views(&v);
    vr_core_recenter();
    xbox_vr_head_angles(NULL, NULL);
    xbox_vr_set_camera_from_head(1);
    for (int i = 0; i < 12; i++) {
        vr_core_set_views(&v);
        if (xbox_vr_cull_width() != (i < 11 ? 140 : 132))
            return 1;
    }
    v.tan_l[0] = -1.8;                 /* a single eye needs the wider frustum */
    vr_core_set_views(&v);
    if (xbox_vr_cull_width() != 140)
        return 2;
    v.tan_l[0] = -1.1;
    xbox_vr_set_scope(1, 12, 60);
    for (int i = 0; i < 3; i++) {
        double distance = i == 0 ? 0.16 : i == 1 ? 0.65 : -0.50;
        for (int h = 0; h < 2; h++) {
            v.grip[h].q = q_ident();
            v.grip[h].p = v3_add(v.head.p, v3(0, -0.075, -distance - 0.06));
            v.aim[h] = v.grip[h];
        }
        vr_core_set_views(&v);
        vr_core_scope_view(&lens);
        if (lens.on != (i != 2) || (!i && vr_core_scope_rect() != 0.375) ||
            (i == 1 && vr_core_scope_rect() != 0.1875))
            return 3 + i;
    }
    xbox_vr_set_scope(0, 12, 60);
    return 0;
}

int main(int argc, char **argv)
{
    float proj[6][16], a[48], b[48], ha[48], hb[48], ident[16], ga[16], gb[16], other[48];
    unsigned long reg_differ = 0;
    unsigned long asked = 0, kept = 0, wrong = 0, differ = 0, refused = 0;
    unsigned long hud_differ = 0, huds = 0;
    double yaw = 0.3, pitch = -0.1, x = 0.0, y = 1.6, fov_tan = 1.0;
    int step, at = 0, scope = 0, phase;
    VrViews v;

    /* Nobody's settings but these. */
    put_env("RECOMP_USER_DIR", ".");
    put_env("RECOMP_VR_SINGLE_PASS", "1");
    put_env("RECOMP_VR_SCOPE", "1");

    projection(proj[0], 60.0, 4.0 / 3.0, 10.0, 20000.0, 1);
    projection(proj[1], 60.0, 4.0 / 3.0, 400.0, 400000.0, 1);
    projection(proj[2], 35.0, 1.0, 10.0, 20000.0, 1);
    projection(proj[3], 60.0, 4.0 / 3.0, 10.0, 20000.0, 0);
    projection(proj[4], 90.0, 16.0 / 9.0, 5.0, 9000.0, 0);
    projection(proj[5], 60.0, 4.0 / 3.0, 10.0, 20000.0, 1);
    memset(ident, 0, sizeof ident);
    ident[0] = ident[5] = ident[10] = ident[15] = 1.0f;
    proj[5][8] = 0.004f;                    /* a title's own depth slice */

    vr_core_set_enabled(1);
    vr_core_set_active(1);
    vr_core_set_multiview(1);
    xbox_vr_set_mode(XBOX_VR_MODE_STEREO);
    int failed = check_quest_views();
    if (failed) {
        fprintf(stderr, "Quest view regression %d\n", failed);
        return 1;
    }
    xbox_vr_set_camera_from_head(0);
    xbox_vr_set_camera_from_head(1);
    views(&v, yaw, pitch, x, y, fov_tan);
    vr_core_set_views(&v);
    vr_core_set_views(&v);                  /* the camera follows the head from the second */

    if (argc > 1 && strcmp(argv[1], "time") == 0) {
        int mode;
        for (mode = 0; mode < 2; mode++) {
            clock_t t0;
            double sum = 0.0;
            vr_core_eye_memo_set(mode);
            t0 = clock();
            for (step = 0; step < 2000000; step++) {
                (void)vr_core_eye_clip(proj[0], VR_EYES_WORLD, NULL, a);
                sum += a[step & 31];
            }
            printf("vr_eye_memo: kept %s: %.0f ns a draw's matrices (sum %.3f)\n",
                   mode ? "on " : "off",
                   (double)(clock() - t0) / CLOCKS_PER_SEC * 1e9 / 2000000.0, sum);
        }
        return 0;
    }

    for (phase = 0; phase < 2; phase++) {
        vr_core_eye_memo_set(phase == 0 ? 2 : 1);
        for (step = 0; step < 20000; step++) {
            uint32_t r = rnd() % 1000u;
            int ra, rb;

            if (r < 30) {                               /* a new frame: the head has moved */
                yaw += (rnd1() - 0.5) * 0.2;
                pitch += (rnd1() - 0.5) * 0.1;
                x += (rnd1() - 0.5) * 0.05;
                y += (rnd1() - 0.5) * 0.02;
                views(&v, yaw, pitch, x, y, fov_tan);
                vr_core_set_views(&v);
            } else if (r < 36) {                        /* the lenses' field of view */
                fov_tan = 0.8 + rnd1() * 0.5;
                views(&v, yaw, pitch, x, y, fov_tan);
                vr_core_set_views(&v);
            } else if (r < 46) {                        /* the scope up or down, at some zoom */
                scope = !scope;
                xbox_vr_set_scope(scope, (float)(5.0 + rnd1() * 30.0), 60.0f);
                vr_core_set_views(&v);
            } else if (r < 52) {
                xbox_vr_set_scope_sight((int)(rnd() % 3u));
            } else if (r < 58) {
                xbox_vr_set_camera_lift((float)(rnd1() * 60.0));
                vr_core_set_views(&v);
            } else if (r < 62) {
                xbox_vr_set_world_scale((float)(50.0 + rnd1() * 100.0));
                vr_core_set_views(&v);
            } else if (r < 66) {
                xbox_vr_set_camera_from_head((int)(rnd() & 1u));
                vr_core_set_views(&v);
                vr_core_set_views(&v);
            } else if (r < 90) {                        /* a hand moved, the head still */
                g_hand_yaw = (rnd1() - 0.5) * 1.5;
                views(&v, yaw, pitch, x, y, fov_tan);
                vr_core_set_views(&v);
            } else if (r < 96) {                        /* ... held out, or brought back */
                g_hand_far = !g_hand_far;
                views(&v, yaw, pitch, x, y, fov_tan);
                vr_core_set_views(&v);
            } else if (r < 102) {                       /* one tangent of each eye's */
                g_tan_up = 0.9 + rnd1() * 0.2;
                views(&v, yaw, pitch, x, y, fov_tan);
                vr_core_set_views(&v);
            } else if (r < 250) {                       /* another of the frame's projections */
                at = (int)(rnd() % 6u);
            }

            if (phase == 0) {
                if (!vr_core_eye_clip(proj[at], VR_EYES_WORLD, NULL, a))
                    refused++;
                continue;
            }
            /* The same draw with the keeping on, then off -- each after a
             * draw of the other handedness, and followed by an eye's view
             * matrix (which is made with the handedness the world's draw
             * leaves behind: a kept answer has to leave it too) and a
             * piece of the HUD. */
            vr_core_eye_memo_set(0);
            (void)vr_core_eye_clip(proj[at < 3 || at == 5 ? 3 : 0], VR_EYES_WORLD, NULL, other);
            vr_core_eye_memo_set(1);
            ra = vr_core_eye_clip(proj[at], VR_EYES_WORLD, NULL, a);
            vr_core_draw_registers(0, ident, ga, 0, 0, 1, 1u, XBOX_VR_TAG_WORLD);
            memset(ha, 0, sizeof ha);
            (void)vr_core_eye_clip(NULL, VR_EYES_HUD, NULL, ha);
            vr_core_eye_memo_set(0);
            (void)vr_core_eye_clip(proj[at < 3 || at == 5 ? 3 : 0], VR_EYES_WORLD, NULL, other);
            rb = vr_core_eye_clip(proj[at], VR_EYES_WORLD, NULL, b);
            vr_core_draw_registers(0, ident, gb, 0, 0, 1, 1u, XBOX_VR_TAG_WORLD);
            memset(hb, 0, sizeof hb);
            huds += (unsigned long)vr_core_eye_clip(NULL, VR_EYES_HUD, NULL, hb);
            if (ra != rb || memcmp(a, b, sizeof a) != 0)
                differ++;
            if (memcmp(ga, gb, sizeof ga) != 0)
                reg_differ++;
            if (memcmp(ha, hb, sizeof ha) != 0)
                hud_differ++;
            if (!ra)
                refused++;
        }
    }
    vr_core_eye_memo_stats(&asked, &kept, &wrong);
    printf("vr_eye_memo: %lu draws asked with the keeping on, %lu answered from what was kept; "
           "checked: %lu wrong; asked twice: %lu differed, %lu view matrices and %lu of %lu HUD pieces after them; "
           "%lu refused\n", asked, kept, wrong, differ, reg_differ, hud_differ, huds, refused);
    if (asked != 40000ul) {
        printf("FAIL: expected 40000 draws through the keeping (was stereo on?)\n");
        return 1;
    }
    if (refused) {
        printf("FAIL: a draw was given no matrices\n");
        return 1;
    }
    if (huds < 10000ul) {
        printf("FAIL: the HUD's pieces were not placed (no world projection kept?)\n");
        return 1;
    }
    if (wrong || differ || hud_differ || reg_differ) {
        printf("FAIL: a kept answer is not the one worked out\n");
        return 1;
    }
    if (kept * 2 < asked) {
        printf("FAIL: fewer than half the draws were answered from what was kept\n");
        return 1;
    }
    printf("OK\n");
    return 0;
}
