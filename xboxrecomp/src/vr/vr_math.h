/*
 * vr_math.h -- the little linear algebra src/vr needs: quaternions, poses
 * and 4x4 affine matrices kept as four rows (the way a title's vertex
 * constants hold them: register i is row i, applied as dp4 to a column
 * vector). Doubles inside, floats at the edges.
 */
#ifndef VR_MATH_H
#define VR_MATH_H

#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

typedef struct { double x, y, z; } VrV3;
typedef struct { double x, y, z, w; } VrQ;
typedef struct { VrQ q; VrV3 p; } VrPose;        /* rotate, then translate */
typedef struct { double m[4][4]; } VrM4;         /* rows */

static inline VrV3 v3(double x, double y, double z) { VrV3 r = { x, y, z }; return r; }
static inline VrV3 v3_add(VrV3 a, VrV3 b) { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static inline VrV3 v3_sub(VrV3 a, VrV3 b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
static inline VrV3 v3_scale(VrV3 a, double s) { return v3(a.x * s, a.y * s, a.z * s); }
static inline double v3_dot(VrV3 a, VrV3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline VrV3 v3_cross(VrV3 a, VrV3 b)
{
    return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}
static inline double v3_len(VrV3 a) { return sqrt(v3_dot(a, a)); }
static inline VrV3 v3_norm(VrV3 a)
{
    double l = v3_len(a);
    return l > 1e-12 ? v3_scale(a, 1.0 / l) : v3(0, 0, 0);
}

static inline VrQ q_ident(void) { VrQ q = { 0, 0, 0, 1 }; return q; }
static inline VrQ q_mul(VrQ a, VrQ b)
{
    VrQ r;
    r.w = a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z;
    r.x = a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y;
    r.y = a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x;
    r.z = a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w;
    return r;
}
static inline VrQ q_conj(VrQ a) { VrQ r = { -a.x, -a.y, -a.z, a.w }; return r; }
static inline VrQ q_norm(VrQ a)
{
    double l = sqrt(a.x * a.x + a.y * a.y + a.z * a.z + a.w * a.w);
    VrQ r = q_ident();
    if (l > 1e-12) { r.x = a.x / l; r.y = a.y / l; r.z = a.z / l; r.w = a.w / l; }
    return r;
}
static inline VrQ q_axis_angle(VrV3 axis, double rad)
{
    VrV3 n = v3_norm(axis);
    double s = sin(rad * 0.5);
    VrQ r = { n.x * s, n.y * s, n.z * s, cos(rad * 0.5) };
    return r;
}
static inline VrV3 q_rotate(VrQ q, VrV3 v)
{
    VrV3 u = v3(q.x, q.y, q.z);
    VrV3 t = v3_scale(v3_cross(u, v), 2.0);
    return v3_add(v3_add(v, v3_scale(t, q.w)), v3_cross(u, t));
}
/* Rotation about +y only, keeping the heading of q (OpenXR: -z forward). */
static inline double q_yaw(VrQ q)
{
    VrV3 f = q_rotate(q, v3(0, 0, -1));
    return atan2(-f.x, -f.z);           /* 0 looking down -z, positive turning left */
}
static inline double q_pitch(VrQ q)
{
    VrV3 f = q_rotate(q, v3(0, 0, -1));
    return atan2(f.y, sqrt(f.x * f.x + f.z * f.z));
}
static inline VrQ q_from_yaw(double yaw) { return q_axis_angle(v3(0, 1, 0), yaw); }
/* The rotation that takes +x, +y, +z to x, y, z (unit and square). */
static inline VrQ q_from_axes(VrV3 x, VrV3 y, VrV3 z)
{
    double t = x.x + y.y + z.z, s;
    VrQ q;
    if (t > 0) {
        s = sqrt(t + 1.0) * 2;
        q.w = 0.25 * s; q.x = (y.z - z.y) / s; q.y = (z.x - x.z) / s; q.z = (x.y - y.x) / s;
    } else if (x.x > y.y && x.x > z.z) {
        s = sqrt(1.0 + x.x - y.y - z.z) * 2;
        q.w = (y.z - z.y) / s; q.x = 0.25 * s; q.y = (y.x + x.y) / s; q.z = (z.x + x.z) / s;
    } else if (y.y > z.z) {
        s = sqrt(1.0 + y.y - x.x - z.z) * 2;
        q.w = (z.x - x.z) / s; q.x = (y.x + x.y) / s; q.y = 0.25 * s; q.z = (z.y + y.z) / s;
    } else {
        s = sqrt(1.0 + z.z - x.x - y.y) * 2;
        q.w = (x.y - y.x) / s; q.x = (z.x + x.z) / s; q.y = (z.y + y.z) / s; q.z = 0.25 * s;
    }
    return q_norm(q);
}

static inline VrPose pose_ident(void) { VrPose p; p.q = q_ident(); p.p = v3(0, 0, 0); return p; }
/* a then b: the pose of b's frame given in a's frame, taken into a's parent. */
static inline VrPose pose_mul(VrPose a, VrPose b)
{
    VrPose r;
    r.q = q_norm(q_mul(a.q, b.q));
    r.p = v3_add(a.p, q_rotate(a.q, b.p));
    return r;
}
static inline VrPose pose_inv(VrPose a)
{
    VrPose r;
    r.q = q_conj(a.q);
    r.p = q_rotate(r.q, v3_scale(a.p, -1.0));
    return r;
}
static inline VrV3 pose_apply(VrPose a, VrV3 v) { return v3_add(a.p, q_rotate(a.q, v)); }

static inline VrM4 m4_ident(void)
{
    VrM4 r;
    int i;
    memset(&r, 0, sizeof r);
    for (i = 0; i < 4; i++) r.m[i][i] = 1.0;
    return r;
}
static inline VrM4 m4_mul(const VrM4 *a, const VrM4 *b)
{
    VrM4 r;
    int i, j, k;
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++) {
            double s = 0;
            for (k = 0; k < 4; k++) s += a->m[i][k] * b->m[k][j];
            r.m[i][j] = s;
        }
    return r;
}
/* The matrix of a pose (column vectors: v' = R v + p), with a scale on the
 * translation and a mirror of z on both sides (right-handed <-> left-handed
 * when flip_z). */
static inline VrM4 m4_from_pose(VrPose a, double tscale, int flip_z)
{
    VrM4 r = m4_ident();
    VrV3 c0 = q_rotate(a.q, v3(1, 0, 0)), c1 = q_rotate(a.q, v3(0, 1, 0)),
         c2 = q_rotate(a.q, v3(0, 0, 1));
    double s = flip_z ? -1.0 : 1.0;
    r.m[0][0] = c0.x;     r.m[0][1] = c1.x;     r.m[0][2] = c2.x * s;
    r.m[1][0] = c0.y;     r.m[1][1] = c1.y;     r.m[1][2] = c2.y * s;
    r.m[2][0] = c0.z * s; r.m[2][1] = c1.z * s; r.m[2][2] = c2.z;
    r.m[0][3] = a.p.x * tscale;
    r.m[1][3] = a.p.y * tscale;
    r.m[2][3] = a.p.z * tscale * s;
    return r;
}
static inline VrM4 m4_translate(double x, double y, double z)
{
    VrM4 r = m4_ident();
    r.m[0][3] = x; r.m[1][3] = y; r.m[2][3] = z;
    return r;
}
static inline void m4_from_rows(VrM4 *out, const float *rows)
{
    int i, j;
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++)
            out->m[i][j] = rows[i * 4 + j];
}
/* The inverse of any invertible 4x4 (Gauss-Jordan, partial pivoting). 0
 * when m is singular, or near enough that the inverse means nothing. */
static inline int m4_inverse(const VrM4 *m, VrM4 *out)
{
    double a[4][8];
    int i, j, k;

    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++) {
            a[i][j] = m->m[i][j];
            a[i][j + 4] = i == j ? 1.0 : 0.0;
        }
    for (i = 0; i < 4; i++) {
        int p = i;
        double best = fabs(a[i][i]), d;
        for (k = i + 1; k < 4; k++)
            if (fabs(a[k][i]) > best) {
                best = fabs(a[k][i]);
                p = k;
            }
        if (best < 1e-12)
            return 0;
        if (p != i)
            for (j = 0; j < 8; j++) {
                double t = a[i][j]; a[i][j] = a[p][j]; a[p][j] = t;
            }
        d = 1.0 / a[i][i];
        for (j = 0; j < 8; j++)
            a[i][j] *= d;
        for (k = 0; k < 4; k++)
            if (k != i && a[k][i] != 0.0) {
                double f = a[k][i];
                for (j = 0; j < 8; j++)
                    a[k][j] -= f * a[i][j];
            }
    }
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++)
            out->m[i][j] = a[i][j + 4];
    return 1;
}
static inline void m4_to_rows(const VrM4 *m, float *rows)
{
    int i, j;
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++)
            rows[i * 4 + j] = (float)m->m[i][j];
}

#endif
