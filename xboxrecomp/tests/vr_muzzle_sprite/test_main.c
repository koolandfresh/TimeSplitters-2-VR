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
 *   fire        one flame at 35 cm, the rest at 5 m, the
 *               batch's middle beside the muzzle           -> the world
 *   no box      the fire's middle with no box given (the
 *               old test, as a caller that gives none gets) -> the hand
 *
 * The last shows the fire's middle does pass the middle's test, so the box
 * is what keeps it in the world. A batch left in the world gets the world's
 * matrices (the same as a world draw's); one on the hand does not.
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
    double m[3], c[3], d[3], mid[3], box[6], flash[6], big[6];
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
    if (fails)
        return 1;
    printf("OK\n");
    return 0;
}
