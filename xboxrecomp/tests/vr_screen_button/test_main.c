/*
 * vr_screen_button -- the VR menu's button beside the virtual screen
 * (src/vr/vr_core.c, screen_button_update / vr_core_screen_button).
 *
 * Both sticks clicked opens the VR menu; while the title's frames are on the
 * virtual screen a button to the screen's right opens it too. This drives
 * the core as a headset's runtime does, with the head turned a little and
 * the hands aimed by hand, and checks:
 *
 *   where       right of the screen's right edge, level with its middle,
 *               facing where the screen was put from
 *   unlit       the hands on the screen: shown, not lit
 *   lit         the right hand aimed at it: lit, the menu still shut
 *   opens       its trigger pulled there: the menu open, the button gone
 *   held        a trigger already held as the aim comes onto it opens
 *               nothing; pulled again, it does
 *   left hand   the off hand opens it too
 *   stereo      in play (the eyes): no button
 *
 * No game, no headset, no renderer: the core alone. Units are metres.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vr_internal.h"

#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#define MKDIR(p) mkdir(p, 0755)
#endif

static void put_env(const char *name, const char *value)
{
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

static int g_bad;
#define CHECK(cond, ...) do { if (!(cond)) { g_bad++; printf("FAIL (line %d): ", __LINE__); \
        printf(__VA_ARGS__); printf("\n"); } } while (0)

static double g_now = 10.0;
static VrViews g_v;
static VrV3 g_target[2];                /* where each hand aims */

static VrQ q_yaw_pitch(double yaw, double pitch)
{
    VrQ a = q_axis_angle(v3(0, 1, 0), yaw), b = q_axis_angle(v3(1, 0, 0), pitch);
    return q_norm(q_mul(a, b));
}

/* A hand at `from` aimed at `to` (its -z along the way). */
static VrPose aimed(VrV3 from, VrV3 to)
{
    VrV3 d = v3_norm(v3_sub(to, from));
    VrPose p;

    p.p = from;
    p.q = q_yaw_pitch(atan2(-d.x, -d.z), atan2(d.y, sqrt(d.x * d.x + d.z * d.z)));
    return p;
}

static void set_views(void)
{
    int e;

    g_v.valid = 1;
    g_v.head.q = q_yaw_pitch(0.25, 0.0);
    g_v.head.p = v3(0.1, 1.6, 0.2);
    for (e = 0; e < 2; e++) {
        g_v.eye[e].q = g_v.head.q;
        g_v.eye[e].p = v3_add(g_v.head.p, q_rotate(g_v.head.q, v3(e ? 0.032 : -0.032, 0.0, 0.0)));
        g_v.tan_l[e] = -1.0;
        g_v.tan_r[e] = 1.0;
        g_v.tan_u[e] = 1.0;
        g_v.tan_d[e] = -1.0;
        g_v.grip[e] = aimed(v3_add(g_v.head.p, q_rotate(g_v.head.q, v3(e ? 0.2 : -0.2, -0.3, -0.35))),
                            g_target[e]);
        g_v.aim[e] = g_v.grip[e];
        g_v.hand_valid[e] = 1;
    }
    vr_core_set_views(&g_v);
}

/* One headset frame, the triggers as given. */
static void frame(float left, float right)
{
    VrControls c;

    memset(&c, 0, sizeof c);
    c.trigger[0] = left;
    c.trigger[1] = right;
    set_views();
    g_now += 1.0 / 72.0;
    vr_core_set_controls(&c, g_now);
}

static void frames(float left, float right, int n)
{
    while (n-- > 0)
        frame(left, right);
}

static void sticks(void)
{
    VrControls c;

    memset(&c, 0, sizeof c);
    c.stick_click[0] = c.stick_click[1] = 1;
    set_views();
    g_now += 1.0 / 72.0;
    vr_core_set_controls(&c, g_now);
    frames(0.0f, 0.0f, 2);
}

int main(int argc, char **argv)
{
    char dir[512], path[600];
    VrScreenButton sb;
    VrPose sp, inv;
    VrV3 mid, local, face;
    double d, half;

    snprintf(dir, sizeof dir, "%s", argc > 1 ? argv[1] : "vr_screen_button_user");
    MKDIR(dir);
    snprintf(path, sizeof path, "%s/vr_menu.conf", dir);
    remove(path);
    put_env("RECOMP_USER_DIR", dir);

    vr_core_set_enabled(1);
    vr_core_set_active(1);
    xbox_vr_set_mode(XBOX_VR_MODE_SCREEN);

    /* The hands on the screen's middle. */
    d = vr_core_screen_distance();
    g_target[0] = g_target[1] = v3(0, 0, 0);
    set_views();
    sp = vr_core_screen_pose();
    mid = pose_apply(sp, v3(0, 0, -d));
    g_target[0] = g_target[1] = mid;
    frames(0.0f, 0.0f, 10);

    /* Where it is. */
    if (!vr_core_screen_button(&sb)) {
        printf("FAIL: no button with the title's frames on the virtual screen\n");
        return 1;
    }
    inv = pose_inv(sp);
    local = pose_apply(inv, sb.pose.p);
    half = d * tan(vr_core_screen_width_deg() * 0.5 * 3.14159265358979 / 180.0);
    face = q_rotate(q_mul(q_conj(sp.q), sb.pose.q), v3(0, 0, 1));
    printf("vr_screen_button: screen %.2f m wide at %.2f m; button %.2f x %.2f m at x %.2f y %.2f z %.2f, "
           "facing %.1f deg off the screen's own\n", 2.0 * half, d, sb.w, sb.h, local.x, local.y, local.z,
           acos(face.z > 1.0 ? 1.0 : face.z) * 180.0 / 3.14159265358979);
    CHECK(local.x - sb.w * 0.5 > half, "the button's left edge (%.2f) is not past the screen's right edge (%.2f)",
          local.x - sb.w * 0.5, half);
    CHECK(local.x - sb.w * 0.5 < half + 0.5, "the button is more than half a metre off the screen (%.2f)",
          local.x - sb.w * 0.5 - half);
    CHECK(fabs(local.y) < 1e-6 && fabs(local.z + d) < 1e-6, "the button is not level with the screen's middle");
    {
        /* Its face points back at where the screen was put from. */
        VrV3 n = v3_norm(v3(-local.x, 0.0, -local.z));
        CHECK(v3_dot(face, n) > 0.9998, "the button does not face where the screen was put from");
    }
    CHECK(sb.w > 0.2f && sb.h > 0.05f && sb.h < sb.w, "the button is %.2f x %.2f m", sb.w, sb.h);
    CHECK(!sb.lit, "the button is lit with the hands on the screen");
    printf("  %-9s  shown, %s\n", "unlit", sb.lit ? "lit" : "not lit");

    /* The right hand aimed at it: lit; the menu still shut. */
    g_target[1] = sb.pose.p;
    frames(0.0f, 0.0f, 10);
    CHECK(vr_core_screen_button(&sb) && sb.lit, "aimed at by the right hand, the button is not lit");
    CHECK(!vr_core_menu_open(), "aiming at the button opened the menu");
    printf("  %-9s  %s\n", "lit", sb.lit ? "lit" : "not lit");

    /* Its trigger: the menu opens, the button goes. */
    frame(0.0f, 1.0f);
    CHECK(vr_core_menu_open(), "the right trigger on the button did not open the menu");
    CHECK(!vr_core_screen_button(&sb), "the button is still shown with the menu open");
    printf("  %-9s  the menu %s\n", "opens", vr_core_menu_open() ? "open" : "shut");
    frames(0.0f, 0.0f, 40);             /* past the menu's half second */
    sticks();
    CHECK(!vr_core_menu_open(), "both sticks did not close the menu");

    /* A trigger already held as the aim comes onto it opens nothing. */
    g_target[1] = mid;
    frames(0.0f, 1.0f, 5);
    g_target[1] = sb.pose.p;
    frames(0.0f, 1.0f, 10);
    CHECK(!vr_core_menu_open(), "a trigger held as the aim came onto the button opened the menu");
    printf("  %-9s  the menu %s\n", "held", vr_core_menu_open() ? "open" : "shut");
    frame(0.0f, 0.0f);
    frame(0.0f, 1.0f);
    CHECK(vr_core_menu_open(), "pulled again on the button, the trigger did not open the menu");
    frames(0.0f, 0.0f, 40);
    sticks();

    /* The left hand. */
    g_target[1] = mid;
    vr_core_screen_button(&sb);
    g_target[0] = sb.pose.p;
    frames(0.0f, 0.0f, 10);
    CHECK(vr_core_screen_button(&sb) && sb.lit, "aimed at by the left hand, the button is not lit");
    frame(1.0f, 0.0f);
    CHECK(vr_core_menu_open(), "the left trigger on the button did not open the menu");
    printf("  %-9s  the menu %s\n", "left hand", vr_core_menu_open() ? "open" : "shut");
    frames(0.0f, 0.0f, 40);
    sticks();

    /* In play: none. */
    xbox_vr_set_mode(XBOX_VR_MODE_STEREO);
    frames(0.0f, 0.0f, 3);
    CHECK(!vr_core_screen_button(&sb), "a button in play (stereo)");
    printf("  %-9s  %s\n", "stereo", vr_core_screen_button(&sb) ? "shown" : "none");

    if (g_bad)
        return 1;
    printf("OK\n");
    return 0;
}
