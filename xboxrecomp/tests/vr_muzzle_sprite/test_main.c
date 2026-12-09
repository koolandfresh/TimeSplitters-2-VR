/*
 * vr_muzzle_sprite -- which of a title's own screen sprites the VR core
 * moves to the gun hand as a muzzle flash, and which it leaves in the world.
 *
 * src/vr/vr_core.c (muzzle_sprite_hand) gives a batch of sprites that the
 * title projected itself (VR_EYES_WORLD_2D) to the gun hand when it is at
 * the gun's muzzle, as the title reported it (xbox_vr_set_scope_muzzle):
 * a muzzle flash drawn among the particles goes with the gun. Until 6 Dec
 * 2026 only the batch's middle was tested, and a fire walked up to passed:
 * one flame a step from the eye and the rest metres off put the middle
 * (half way in clip z / w, which crowds distance towards the eye) beside
 * the muzzle, and the whole fire followed the hand. Now every corner of the
 * batch's box (vr_core_set_sprite_box) has to be near the muzzle too.
 *
 * This drives the core as a headset's runtime and a title do and asks for
 * a sprite batch's matrices in four cases:
 *
 *   flash       a 24 cm sprite at the muzzle               -> the hand
 *   big flash   a 40 cm one                                -> the hand
 *   plasma      an 80 cm one, all at one depth             -> the hand
 *   wide        a flat batch 1.6 m across at the muzzle    -> the world
 *   fire        one flame at 35 cm, the rest at 5 m, the
 *               batch's middle beside the muzzle           -> the world
 *   no box      the fire's middle with no box given (the
 *               old test, as a caller that gives none gets) -> the hand
 *
 * The last shows the fire's middle does pass the middle's test, so the box
 * is what keeps it in the world. A batch left in the world gets the world's
 * matrices (the same as a world draw's); one on the hand does not.
 *
 * Then which projection the sprites go back through (vr_core_eye_clip,
 * note_scale): the world's, not a narrower one drawn through the same near
 * plane after it (a far brazier's flames shrank to a speck so in Aztec
 * Ruins), and a scope's zoomed-in projection from the frame it starts.
 *
 * Last, the hand held out where the title draws its gun, its muzzle 10 cm
 * from the title's: a sprite the title started at the hand's muzzle itself
 * (a gun's charge or steam) stays in the world, and a flash at the title's
 * muzzle still goes with the hand -- unless the title draws it as the
 * world's (xbox_vr_set_world_sprites: its particles), when it stays.
 *
 * And a gun's sprite the title says belongs at its muzzle
 * (xbox_vr_set_gun_sprites_at_muzzle, TimeSplitters 2's Lasergun glow):
 * drawn off the muzzle on the screen and at any depth, its middle is put at
 * the muzzle of the gun in the hand.
 *
 * Last, a sprite drawn in a slice of depth of its own (vr_core_set_draw_depth:
 * TimeSplitters 2's overheat steam, in its gun's slice of the depth buffer):
 * put back where it was drawn for, in its own slice, not at the world's
 * nearest; one in the world's slice gets the world's matrices unchanged.
 *
 * No game, no headset, no renderer: the core alone. Units are metres.
 */
#include <math.h>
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

/* A perspective projection's rows as a title uploads them (w = +z). */
static void projection(float *r, double fov_deg, double aspect, double zn, double zf)
{
    double f = 1.0 / tan(fov_deg * 0.5 * 3.14159265358979 / 180.0);

    memset(r, 0, 16 * sizeof(float));
    r[0] = (float)(f / aspect);
    r[5] = (float)f;
    r[10] = (float)(zf / (zf - zn));
    r[11] = (float)(-zn * zf / (zf - zn));
    r[14] = 1.0f;
}

/* A point in the title's camera space to its screen (x, y -1..1) and z / w. */
static void to_screen(const float *r, double x, double y, double z, double out[3])
{
    double p[4] = { x, y, z, 1.0 }, c[4];
    int i;

    for (i = 0; i < 4; i++)
        c[i] = r[i * 4] * p[0] + r[i * 4 + 1] * p[1] + r[i * 4 + 2] * p[2] + r[i * 4 + 3] * p[3];
    out[0] = c[0] / c[3];
    out[1] = c[1] / c[3];
    out[2] = c[2] / c[3];
}

static VrQ q_yaw_pitch(double yaw, double pitch)
{
    VrQ a = q_axis_angle(v3(0, 1, 0), yaw), b = q_axis_angle(v3(1, 0, 0), pitch);
    return q_norm(q_mul(a, b));
}

static void views(VrViews *v)
{
    int e;

    memset(v, 0, sizeof *v);
    v->valid = 1;
    v->head.q = q_yaw_pitch(0.3, -0.1);
    v->head.p = v3(0.0, 1.6, 0.1);
    for (e = 0; e < 2; e++) {
        v->eye[e].q = v->head.q;
        v->eye[e].p = v3_add(v->head.p, q_rotate(v->head.q, v3(e ? 0.032 : -0.032, 0.0, 0.0)));
        v->tan_l[e] = -1.0;
        v->tan_r[e] = 1.0;
        v->tan_u[e] = 1.0;
        v->tan_d[e] = -1.0;
        v->grip[e].q = q_yaw_pitch(0.3 + 0.2 * (e ? 1 : -1), -0.4);
        v->grip[e].p = v3_add(v->head.p, v3(e ? 0.2 : -0.2, -0.3, -0.35));
        v->aim[e] = v->grip[e];
        v->hand_valid[e] = 1;
    }
}

static float g_proj[16], g_world[48];

/* A batch's matrices: 1 if they are the world's (left in the world), 0 if
 * not (on the hand), -1 if none were given. `box` NULL gives none. */
static int batch_in_world(const char *name, const double mid[3], const double *box)
{
    float out[48];

    vr_core_set_sprite_mid((float)mid[0], (float)mid[1]);
    vr_core_set_sprite_z(mid[2]);
    if (box)
        vr_core_set_sprite_box((float)box[0], (float)box[1], (float)box[2], (float)box[3], box[4], box[5]);
    if (!vr_core_eye_clip(g_proj, VR_EYES_WORLD_2D, NULL, out)) {
        printf("  %-9s  given no matrices\n", name);
        return -1;
    }
    printf("  %-9s  %s\n", name, memcmp(out, g_world, 32 * sizeof(float)) == 0 ? "in the world" : "on the hand");
    return memcmp(out, g_world, 32 * sizeof(float)) == 0;
}

int main(void)
{
    /* The muzzle in the title's camera space: right, down, ahead. */
    const double mz[3] = { 0.18, -0.22, 0.55 };
    double m[3], c[3], d[3], mid[3], box[6], flash[6], big[6], plasma[6], wide[6];
    int fails = 0, r;
    VrViews v;

    put_env("RECOMP_USER_DIR", ".");
    put_env("RECOMP_VR_SINGLE_PASS", "1");
    put_env("RECOMP_VR_UNITS_PER_METRE", "1");

    projection(g_proj, 60.0, 16.0 / 9.0, 0.1, 1000.0);
    vr_core_set_enabled(1);
    vr_core_set_active(1);
    vr_core_set_multiview(1);
    xbox_vr_set_mode(XBOX_VR_MODE_STEREO);
    xbox_vr_set_camera_from_head(1);
    views(&v);
    vr_core_set_views(&v);
    vr_core_set_views(&v);

    /* A world draw through the world's projection: the reference the
     * sprites go back through, and the matrices a batch left in the world
     * gets. */
    if (!vr_core_eye_clip(g_proj, VR_EYES_WORLD, NULL, g_world)) {
        printf("FAIL: a world draw was given no matrices (was stereo on?)\n");
        return 1;
    }
    xbox_vr_set_scope_muzzle(1, (float)mz[0], (float)mz[1], (float)mz[2]);
    to_screen(g_proj, mz[0], mz[1], mz[2], m);

    /* A flash: a square sprite at the muzzle, facing the eye. */
    to_screen(g_proj, mz[0] - 0.12, mz[1] - 0.12, mz[2], c);
    to_screen(g_proj, mz[0] + 0.12, mz[1] + 0.12, mz[2], d);
    flash[0] = c[0]; flash[1] = c[1]; flash[2] = d[0]; flash[3] = d[1]; flash[4] = flash[5] = m[2];
    to_screen(g_proj, mz[0] - 0.20, mz[1] - 0.20, mz[2], c);
    to_screen(g_proj, mz[0] + 0.20, mz[1] + 0.20, mz[2], d);
    big[0] = c[0]; big[1] = c[1]; big[2] = d[0]; big[3] = d[1]; big[4] = big[5] = m[2];
    /* A plasma gun's: 80 cm across, all at one depth (its corners 0.57 m
     * from the muzzle; the headset's reached 0.51-0.61 m). And something
     * flat at the muzzle 1.6 m across, which is not a flash. */
    to_screen(g_proj, mz[0] - 0.40, mz[1] - 0.40, mz[2], c);
    to_screen(g_proj, mz[0] + 0.40, mz[1] + 0.40, mz[2], d);
    plasma[0] = c[0]; plasma[1] = c[1]; plasma[2] = d[0]; plasma[3] = d[1]; plasma[4] = plasma[5] = m[2];
    to_screen(g_proj, mz[0] - 0.80, mz[1] - 0.80, mz[2], c);
    to_screen(g_proj, mz[0] + 0.80, mz[1] + 0.80, mz[2], d);
    wide[0] = c[0]; wide[1] = c[1]; wide[2] = d[0]; wide[3] = d[1]; wide[4] = wide[5] = m[2];

    /* A fire walked up to: one flame 35 cm ahead and the rest at 5 m, over
     * a wide stretch of the screen, with its middle where the muzzle is on
     * the screen and half way between the two depths in z / w, as
     * d3d8_device.c's vr_2d_wild works the middle out. */
    to_screen(g_proj, 0.0, 0.0, 0.35, c);
    to_screen(g_proj, 0.0, 0.0, 5.0, d);
    box[0] = m[0] - 0.5; box[1] = m[1] - 0.4; box[2] = m[0] + 0.5; box[3] = m[1] + 0.4;
    box[4] = c[2]; box[5] = d[2];
    mid[0] = m[0]; mid[1] = m[1]; mid[2] = (c[2] + d[2]) * 0.5;
    printf("vr_muzzle_sprite: the fire's middle is %.2f m ahead (z/w %.4f); the muzzle %.2f m\n",
           0.1 / (1.0 - mid[2] * (1000.0 - 0.1) / 1000.0), mid[2], mz[2]);

    if (batch_in_world("flash", m, flash) != 0) {
        printf("FAIL: a 24 cm flash at the muzzle was not moved to the hand\n");
        fails++;
    }
    if (batch_in_world("big flash", m, big) != 0) {
        printf("FAIL: a 40 cm flash at the muzzle was not moved to the hand\n");
        fails++;
    }
    if (batch_in_world("plasma", m, plasma) != 0) {
        printf("FAIL: an 80 cm flash at the muzzle, all at one depth, was not moved to the hand\n");
        fails++;
    }
    if (batch_in_world("wide", m, wide) != 1) {
        printf("FAIL: a flat batch 1.6 m across went with the hand as a flash\n");
        fails++;
    }
    if (batch_in_world("fire", mid, box) != 1) {
        printf("FAIL: a fire reaching 5 m off went with the hand\n");
        fails++;
    }
    r = batch_in_world("no box", mid, NULL);
    if (r != 0) {
        printf("FAIL: the fire's middle alone does not pass the middle's test, so this "
               "test no longer shows what the box is for\n");
        fails++;
    }

    /* Off the muzzle altogether: in the world, box or not. */
    to_screen(g_proj, mz[0] - 1.0, mz[1] + 0.8, 3.0, c);
    if (batch_in_world("elsewhere", c, NULL) != 1) {
        printf("FAIL: a sprite nowhere near the muzzle went with the hand\n");
        fails++;
    }

    /* The next frame: the world, then a draw through its near plane and a
     * projection a fifth as wide (as a far brazier's flames were put back
     * through in Aztec Ruins). The sprites still go back through the
     * world's. */
    vr_core_eye_frame();
    {
        float narrow[16], out[48], zoom[16], zoom_world[48];
        int i;

        for (i = 0; i < 3; i++)
            vr_core_eye_clip(g_proj, VR_EYES_WORLD, NULL, out);
        projection(narrow, 13.0, 16.0 / 9.0, 0.1, 1000.0);
        vr_core_eye_clip(narrow, VR_EYES_WORLD, NULL, out);
        if (batch_in_world("narrow", c, NULL) != 1) {
            printf("FAIL: after a draw through a narrower projection at the world's near plane, "
                   "a sprite was not put back through the world's\n");
            fails++;
        }

        /* A scope zooming in: the world's own projection narrower from this
         * frame on. Drawn the most this frame, it is the world's at once. */
        vr_core_eye_frame();
        projection(zoom, 30.0, 16.0 / 9.0, 0.1, 1000.0);
        for (i = 0; i < 3; i++)
            vr_core_eye_clip(zoom, VR_EYES_WORLD, NULL, zoom_world);
        vr_core_set_sprite_mid((float)c[0], (float)c[1]);
        vr_core_set_sprite_z(c[2]);
        if (!vr_core_eye_clip(zoom, VR_EYES_WORLD_2D, NULL, out) ||
            memcmp(out, zoom_world, 32 * sizeof(float)) != 0) {
            printf("FAIL: in the frame a scope zoomed in, a sprite was not put back through the "
                   "world's new projection\n");
            fails++;
        } else {
            printf("  %-9s  in the world\n", "zoomed");
        }
    }

    /* The hand held out where the title draws its gun: the muzzle of the
     * gun in the hand 10 cm to the right of the title's. A sprite at the
     * hand's muzzle (one the title started there itself) stays in the
     * world; a flash at the title's muzzle still goes with the hand. */
    {
        const double want[3] = { mz[0] + 0.10, mz[1], mz[2] };
        float in[3] = { (float)mz[0], (float)mz[1], (float)mz[2] }, a[3];
        double dc[3], e2 = 0.0, at[6], d0[3], d1[3];
        VrV3 d;
        int e, i;

        vr_core_eye_frame();
        views(&v);
        for (e = 0; e < 2; e++) {
            v.grip[e] = v.head;
            v.aim[e] = v.head;
        }
        vr_core_set_views(&v);
        vr_core_set_views(&v);
        xbox_vr_gun_point(XBOX_VR_HAND_RIGHT, in, a);
        /* Moved by the difference, in the world (the title's z is ahead,
         * the head's -z). */
        for (i = 0; i < 3; i++)
            dc[i] = want[i] - a[i];
        d = q_rotate(v.head.q, v3(dc[0], dc[1], -dc[2]));
        for (e = 0; e < 2; e++) {
            v.grip[e].p = v3_add(v.grip[e].p, d);
            v.aim[e] = v.grip[e];
        }
        vr_core_set_views(&v);
        vr_core_set_views(&v);
        xbox_vr_gun_point(XBOX_VR_HAND_RIGHT, in, a);
        for (i = 0; i < 3; i++)
            e2 += (a[i] - want[i]) * (a[i] - want[i]);
        if (sqrt(e2) > 0.005) {
            printf("FAIL: could not put the hand's muzzle 10 cm from the title's (it is %.3f m off)\n",
                   sqrt(e2));
            fails++;
        } else {
            for (i = 0; i < 3; i++)
                vr_core_eye_clip(g_proj, VR_EYES_WORLD, NULL, g_world);
            to_screen(g_proj, a[0], a[1], a[2], c);
            to_screen(g_proj, a[0] - 0.12, a[1] - 0.12, a[2], d0);
            to_screen(g_proj, a[0] + 0.12, a[1] + 0.12, a[2], d1);
            at[0] = d0[0]; at[1] = d0[1]; at[2] = d1[0]; at[3] = d1[1]; at[4] = at[5] = c[2];
            if (batch_in_world("at hand", c, at) != 1) {
                printf("FAIL: a sprite at the muzzle of the gun in the hand went with the hand "
                       "(moved as far again)\n");
                fails++;
            }
            if (batch_in_world("flash", m, flash) != 0) {
                printf("FAIL: with the hand's muzzle 10 cm off, a flash at the title's muzzle was "
                       "not moved to the hand\n");
                fails++;
            }
            /* The same sprite drawn while the title says its sprites are
             * the world's (xbox_vr_set_world_sprites, a particle that drifted
             * from the hand's muzzle to the title's): left in the world. */
            xbox_vr_set_world_sprites(1);
            r = batch_in_world("world's", m, flash);
            xbox_vr_set_world_sprites(0);
            if (r != 1) {
                printf("FAIL: a sprite drawn as the world's, at the title's muzzle, went with the hand\n");
                fails++;
            }
        }
    }
    /* A gun's sprite the title says belongs at its muzzle
     * (xbox_vr_set_gun_sprites_at_muzzle), drawn a few centimetres off the
     * muzzle on the screen and at a depth that is not the muzzle's (a glow
     * not depth-tested with the world): wherever it was drawn in depth, its
     * middle goes to the muzzle of the gun in the hand, in both eyes. With
     * the switch off, the same draw is put back at its own depth. */
    {
        float in[3] = { (float)mz[0], (float)mz[1], (float)mz[2] }, a[3], k[48], k_off[48];
        const double zs[3] = { 0.02, 0.5, 0.995 };
        double at[3], s[3], far = 0.0;
        int e, i, j;

        for (i = 0; i < 3; i++)
            vr_core_eye_clip(g_proj, VR_EYES_WORLD, NULL, g_world);
        xbox_vr_gun_point(XBOX_VR_HAND_RIGHT, in, a);
        to_screen(g_proj, a[0], a[1], a[2], at);
        to_screen(g_proj, mz[0] + 0.04, mz[1] - 0.03, mz[2], s);
        xbox_vr_set_gun_sprites_at_muzzle(1);
        vr_core_set_sprite_mid((float)s[0], (float)s[1]);
        vr_core_set_sprite_z(zs[0]);
        if (!vr_core_eye_clip(g_proj, VR_EYES_GUN_2D_RIGHT, NULL, k)) {
            printf("FAIL: a gun's sprite for its muzzle was given no matrices\n");
            fails++;
        } else {
            for (j = 0; j < 3; j++) {
                for (e = 0; e < 2; e++) {
                    const double p[4] = { s[0], s[1], zs[j], 1.0 }, q[4] = { at[0], at[1], at[2], 1.0 };
                    double got[4], want[4];
                    int r;

                    for (r = 0; r < 4; r++) {
                        const float *g = k + e * 16 + r * 4, *w = g_world + e * 16 + r * 4;
                        got[r] = g[0] * p[0] + g[1] * p[1] + g[2] * p[2] + g[3] * p[3];
                        want[r] = w[0] * q[0] + w[1] * q[1] + w[2] * q[2] + w[3] * q[3];
                    }
                    for (r = 0; r < 3; r++) {
                        double d = fabs(got[r] / got[3] - want[r] / want[3]);
                        if (d > far)
                            far = d;
                    }
                }
            }
            printf("  %-9s  at the hand's muzzle, %.6f off it on the eyes' screens\n", "muzzle", far);
            if (far > 2e-4) {
                printf("FAIL: a gun's sprite for its muzzle was not put at the muzzle of the gun "
                       "in the hand\n");
                fails++;
            }
        }
        xbox_vr_set_gun_sprites_at_muzzle(0);
        if (!vr_core_eye_clip(g_proj, VR_EYES_GUN_2D_RIGHT, NULL, k_off) ||
            memcmp(k, k_off, 32 * sizeof(float)) == 0) {
            printf("FAIL: with the switch off, a gun's sprite was still put at its muzzle\n");
            fails++;
        }
    }
    /* A sprite drawn in a slice of depth of its own (vr_core_set_draw_depth):
     * TimeSplitters 2's world is in 0.0092-1 of the depth buffer and its gun,
     * with the gun's overheat steam, in 0.0053-0.0092. A puff of steam 20 cm
     * past the muzzle goes back where it was drawn for, in both eyes, and
     * gives the eyes a depth in its own slice; taken as the world's (no
     * slice said) it went to the world's nearest, 0.1 m from the eye. A
     * sprite in the world's own slice gets the world's matrices, unchanged. */
    {
        const float wa = 0.990842f, wb = 0.009158f, ga = 0.003901f, gb = 0.005257f;
        const double pt[3] = { mz[0] + 0.03, mz[1] + 0.05, mz[2] + 0.20 };
        float wp[16], wk[48], k[48], k_old[48], k_same[48], k_none[48];
        double s[3], zs, far_xy = 0.0, far_z = 0.0, old_xy = 0.0;
        int e, i, j, ok;

        /* The world's projection as its program folds it (d3d8_vsh.c). */
        memcpy(wp, g_proj, sizeof wp);
        for (j = 0; j < 4; j++)
            wp[8 + j] = g_proj[8 + j] * wa + g_proj[12 + j] * wb;
        for (j = 0; j < 2; j++) {
            vr_core_eye_frame();
            for (i = 0; i < 3; i++) {
                vr_core_set_draw_depth(wa, wb, 1);
                vr_core_eye_clip(wp, VR_EYES_WORLD, NULL, wk);
            }
        }
        to_screen(g_proj, pt[0], pt[1], pt[2], s);   /* the title's own z / w */
        zs = s[2] * ga + gb;                         /* in the gun's slice, as the eyes get it */
        vr_core_set_sprite_mid((float)s[0], (float)s[1]);
        vr_core_set_sprite_z(s[2]);
        xbox_vr_set_world_sprites(1);
        vr_core_set_draw_depth(ga, gb, 1);
        ok = vr_core_eye_clip(wp, VR_EYES_WORLD_2D, NULL, k);
        vr_core_set_draw_depth(1.0f, 0.0f, 0);
        ok = ok && vr_core_eye_clip(wp, VR_EYES_WORLD_2D, NULL, k_old);
        vr_core_set_draw_depth(wa, wb, 1);
        ok = ok && vr_core_eye_clip(wp, VR_EYES_WORLD_2D, NULL, k_same);
        ok = ok && vr_core_eye_clip(wp, VR_EYES_WORLD_2D, NULL, k_none);
        xbox_vr_set_world_sprites(0);
        if (!ok) {
            printf("FAIL: a sprite in a slice of depth of its own was given no matrices\n");
            fails++;
        } else {
            for (e = 0; e < 2; e++) {
                const double p[4] = { s[0], s[1], zs, 1.0 };
                double q[4] = { pt[0], pt[1], pt[2], 1.0 }, wq[4], got[4], old[4], want[4];
                int r;

                for (r = 0; r < 4; r++)
                    wq[r] = wp[r * 4] * q[0] + wp[r * 4 + 1] * q[1] + wp[r * 4 + 2] * q[2] + wp[r * 4 + 3] * q[3];
                for (r = 0; r < 4; r++) {
                    const float *g = k + e * 16 + r * 4, *o = k_old + e * 16 + r * 4, *w = wk + e * 16 + r * 4;
                    got[r] = g[0] * p[0] + g[1] * p[1] + g[2] * p[2] + g[3] * p[3];
                    old[r] = o[0] * p[0] + o[1] * p[1] + o[2] * p[2] + o[3] * p[3];
                    want[r] = w[0] * wq[0] + w[1] * wq[1] + w[2] * wq[2] + w[3] * wq[3];
                }
                for (r = 0; r < 2; r++) {
                    double d = fabs(got[r] / got[3] - want[r] / want[3]), o = fabs(old[r] / old[3] - want[r] / want[3]);
                    if (d > far_xy)
                        far_xy = d;
                    if (o > old_xy)
                        old_xy = o;
                }
                {
                    /* Its depth in the eye, in the gun's slice: the world's
                     * z / w there taken back to the title's, then into it. */
                    double zw = (want[2] / want[3] - wb) / wa * ga + gb, d = fabs(got[2] / got[3] - zw);
                    if (d > far_z)
                        far_z = d;
                }
            }
            printf("  %-9s  %.6f off where it was drawn for on the eyes' screens (taken as the world's "
                   "it was %.4f off), its depth %.2g off its slice's\n", "slice", far_xy, old_xy, far_z);
            if (far_xy > 2e-4) {
                printf("FAIL: a sprite drawn in a slice of depth of its own was not put back where it "
                       "was drawn for\n");
                fails++;
            }
            if (far_z > 1e-5) {
                printf("FAIL: a sprite drawn in a slice of depth of its own was not given a depth in "
                       "its slice\n");
                fails++;
            }
            if (old_xy < 0.01) {
                printf("FAIL: taken as the world's, the sprite was not misplaced, so this test does "
                       "not show what the slice is for\n");
                fails++;
            }
            if (memcmp(k_same, k_none, 32 * sizeof(float)) != 0 || memcmp(k_same, wk, 32 * sizeof(float)) != 0) {
                printf("FAIL: a sprite in the world's own slice did not get the world's matrices\n");
                fails++;
            }
        }
    }
    if (fails)
        return 1;
    printf("OK\n");
    return 0;
}
