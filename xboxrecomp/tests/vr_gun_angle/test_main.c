/*
 * vr_gun_angle -- GUN ANGLE (the VR menu's Weapons page), on the VR core
 * alone: no game, no headset, no renderer.
 *
 * The gun can be tipped in the hand for players whose straight wrist points
 * the controller's own aim too high. The angle goes into the hands' aim as
 * each view arrives, so what must hold is that everything about the gun
 * turns by it together and nothing else moves:
 *
 *   - at 0 the aim is the controller's, bit for bit
 *   - at any other angle each hand's aim is tipped by exactly that, about
 *     the hand's own right, however the hand is held
 *   - the gun's model, its shots and its scope point the same way, and the
 *     gun stays where the hand holds it
 *   - fists, and the virtual screen's pointer, keep the controller's aim
 *   - the wrist HUD's place and FLICK RELOAD go by the arm, not the gun
 *   - held in two hands, the gun points along them whatever the angle is
 *   - the menu's row steps by a degree, stops at its ends, goes back with
 *     Page defaults, and is kept in vr_menu.conf and read back
 *
 * The core's source is built into the test, for its state.
 */
#include "vr_core.c"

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
#define CHECK(cond, ...) do { if (!(cond)) { g_bad++; fprintf(stderr, "FAIL (line %d): ", __LINE__); \
        fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define DEG (M_PI / 180.0)
static const double k_angles[] = { -45.0, -20.0, -1.0, 0.0, 1.0, 10.0, 45.0 };
#define ANGLES ((int)(sizeof k_angles / sizeof k_angles[0]))

static VrV3 fwd(VrQ q) { return q_rotate(q, v3(0, 0, -1)); }
static VrV3 right(VrQ q) { return q_rotate(q, v3(1, 0, 0)); }
static double apart(VrV3 a, VrV3 b) { return v3_len(v3_sub(a, b)); }

/* A player standing: the head, and both hands held `yaw`, `pitch`, `roll`. */
static VrViews views(double yaw, double pitch, double roll)
{
    VrViews v;
    int h, e;

    memset(&v, 0, sizeof v);
    v.valid = 1;
    v.head.q = q_ident();
    v.head.p = v3(0, 1.65, 0);
    for (e = 0; e < 2; e++) {
        v.eye[e] = v.head;
        v.eye[e].p.x = e ? 0.032 : -0.032;
        v.tan_l[e] = -1.0; v.tan_r[e] = 1.0; v.tan_u[e] = 1.0; v.tan_d[e] = -1.0;
    }
    for (h = 0; h < 2; h++) {
        VrQ q = q_mul(q_mul(q_from_yaw(yaw * DEG), q_axis_angle(v3(1, 0, 0), pitch * DEG)),
                      q_axis_angle(v3(0, 0, 1), roll * DEG));
        v.hand_valid[h] = 1;
        v.grip[h].q = q;
        v.grip[h].p = v3(h ? 0.2 : -0.2, 1.3, -0.35);
        v.aim[h].q = q;
        v.aim[h].p = v3_add(v.grip[h].p, q_rotate(q, v3(0.0, 0.01, -0.05)));
    }
    return v;
}

static void play(void)
{
    S.mode = XBOX_VR_MODE_STEREO;
    S.active = 1;
    S.bare_hands = 0;
    S.two_hand = 0;
    memset(&S.c, 0, sizeof S.c);
}

static void check_aim(void)
{
    static const double held[][3] = { { 0, 0, 0 }, { 25, 40, 0 }, { -70, -30, 15 }, { 160, 10, -80 } };
    int i, a, h, k;

    play();
    for (i = 0; i < 4; i++)
        for (a = 0; a < ANGLES; a++) {
            VrViews v = views(held[i][0], held[i][1], held[i][2]);
            double deg = k_angles[a];

            S.gun_angle = deg;
            vr_core_set_views(&v);
            for (h = 0; h < 2; h++) {
                VrV3 f0 = fwd(v.aim[h].q), u0 = q_rotate(v.aim[h].q, v3(0, 1, 0));
                VrV3 want = v3_add(v3_scale(f0, cos(deg * DEG)), v3_scale(u0, sin(deg * DEG)));
                float o[3], d[3], in[3] = { 0, 0, 0 }, p0[3], p1[3];
                double s, len, dot;

                if (deg == 0.0)
                    CHECK(!memcmp(&S.v.aim[h], &v.aim[h], sizeof v.aim[h]), "hand %d: moved at 0 degrees", h);
                CHECK(apart(fwd(S.v.aim[h].q), want) < 1e-9, "hand %d, held %d: not tipped by %.0f", h, i, deg);
                CHECK(apart(right(S.v.aim[h].q), right(v.aim[h].q)) < 1e-9,
                      "hand %d, held %d: %.0f degrees leaned it sideways", h, i, deg);
                CHECK(fabs(v3_len(v3_sub(S.v.aim[h].p, v.grip[h].p)) -
                           v3_len(v3_sub(v.aim[h].p, v.grip[h].p))) < 1e-9, "the aim's start left the grip");
                CHECK(!memcmp(&S.v.grip[h], &v.grip[h], sizeof v.grip[h]), "the grip moved");
                CHECK(apart(fwd(aim_untipped(h)), f0) < 1e-9, "aim_untipped is not the controller's aim");

                /* The shot against the gun as drawn: two points of the model,
                 * one ahead of the other, in the title's camera space. */
                CHECK(xbox_vr_hand_aim(h, o, d), "no aim for hand %d", h);
                xbox_vr_gun_point(h, in, p0);
                in[2] = S.flip_z ? 1.0f : -1.0f;
                xbox_vr_gun_point(h, in, p1);
                for (len = 0, k = 0; k < 3; k++)
                    len += (double)(p1[k] - p0[k]) * (p1[k] - p0[k]);
                len = sqrt(len);
                s = S.flip_z ? 1.0 : -1.0;      /* the shot's z is forward always */
                dot = ((p1[0] - p0[0]) * d[0] + (p1[1] - p0[1]) * d[1] + s * (p1[2] - p0[2]) * d[2]) / len;
                CHECK(dot > 0.999999, "hand %d, %.0f degrees: shots leave %.3f degrees off the barrel", h, deg,
                      acos(dot > 1 ? 1 : dot) / DEG);
            }
        }
}

/* The gun is held at the same place whatever the angle: its anchor. */
static void check_place(void)
{
    VrViews v = views(10, 5, 0);
    float at[3] = { 0.1f, -0.2f, 0.4f }, p[ANGLES][3];
    int a, k;

    play();
    xbox_vr_set_gun_anchor(XBOX_VR_HAND_RIGHT, at[0], at[1], at[2]);
    for (a = 0; a < ANGLES; a++) {
        S.gun_angle = k_angles[a];
        vr_core_set_views(&v);
        xbox_vr_gun_point(XBOX_VR_HAND_RIGHT, at, p[a]);
        for (k = 0; k < 3; k++)
            CHECK(fabs(p[a][k] - p[0][k]) < 1e-4, "%.0f degrees moved the gun in the hand", k_angles[a]);
    }
}

static void check_scope(void)
{
    VrViews v = views(-15, 20, 5);

    play();
    S.scope_layer = S.scope_on = 1;
    S.gun_angle = -20.0;
    vr_core_set_views(&v);
    CHECK(S.scope_vis, "no scope to check");
    CHECK(apart(fwd(S.scope_cam.q), fwd(S.v.aim[1].q)) < 1e-9, "the scope looks beside the shots");
    CHECK(apart(fwd(S.scope_cam.q), fwd(v.aim[1].q)) > 0.3, "the scope did not take the angle");
    S.scope_layer = S.scope_on = 0;
}

static void check_kept(void)
{
    VrViews v = views(30, 10, 0);
    VrV3 c0, c, r, u;
    double fc, gz, ds;
    int a, h;

    /* Fists, and the virtual screen's pointer. */
    play();
    S.gun_angle = -30.0;
    S.bare_hands = 1;
    vr_core_set_views(&v);
    for (h = 0; h < 2; h++)
        CHECK(!memcmp(&S.v.aim[h], &v.aim[h], sizeof v.aim[h]), "a fist was tipped");
    play();
    S.mode = XBOX_VR_MODE_SCREEN;
    vr_core_set_views(&v);
    for (h = 0; h < 2; h++)
        CHECK(!memcmp(&S.v.aim[h], &v.aim[h], sizeof v.aim[h]), "the virtual screen's pointer was tipped");

    /* The wrist HUD's place. */
    play();
    S.wrist_along = 0.10;
    S.gun_angle = 0.0;
    vr_core_set_views(&v);
    CHECK(wrist_frame(XBOX_VR_HAND_LEFT, &c0, &r, &u, &fc, &gz, &ds), "no wrist to check");
    for (a = 0; a < ANGLES; a++) {
        S.gun_angle = k_angles[a];
        vr_core_set_views(&v);
        CHECK(wrist_frame(XBOX_VR_HAND_LEFT, &c, &r, &u, &fc, &gz, &ds), "the wrist went");
        CHECK(apart(c, c0) < 1e-9, "%.0f degrees moved the wrist HUD %.1f mm", k_angles[a], apart(c, c0) * 1000.0);
    }
}

/* The right hand's steepest pull down through `from` to `to` degrees, 10
 * radians a second: whether FLICK RELOAD took it. */
static int flicked(double angle, double from, double to)
{
    static double now = 1000.0;
    VrControls c;
    double p, was;

    play();
    S.flick = 1;
    S.punch = 0;
    S.gun_angle = angle;
    memset(&c, 0, sizeof c);
    now += 5.0;
    was = S.flick_next;
    for (p = from; p > to; p -= 10.0 / DEG / 72.0) {
        VrViews v = views(0, p, 0);
        now += 1.0 / 72.0;
        vr_core_set_views(&v);
        S.mode = XBOX_VR_MODE_STEREO;
        vr_core_set_controls(&c, now);
    }
    S.flick = 0;
    return S.flick_next != was;
}

static void check_flick(void)
{
    int a;

    for (a = 0; a < ANGLES; a++) {
        CHECK(flicked(k_angles[a], 30.0, -50.0), "%.0f degrees: a flick down was missed", k_angles[a]);
        CHECK(!flicked(k_angles[a], 40.0, -10.0), "%.0f degrees: a hand not yet down reloaded", k_angles[a]);
    }
}

static void check_two_hands(void)
{
    VrViews v = views(0, 0, 0);
    VrV3 along;
    int a;

    v.grip[1].p = v3(0.10, 1.40, -0.25);
    v.grip[0].p = v3(0.05, 1.42, -0.60);
    along = v3_norm(v3_sub(v.grip[0].p, v.grip[1].p));
    for (a = 0; a < ANGLES; a++) {
        if (fabs(k_angles[a]) > 20.0)
            continue;                   /* the barrel is not at the other hand to take hold of */
        play();
        S.steady = 0;
        S.two_hand = 1;
        S.two_guns_prev = 0;
        S.c.squeeze[0] = 1.0f;
        S.gun_angle = k_angles[a];
        vr_core_set_views(&v);
        CHECK(S.steady, "%.0f degrees: the other hand did not take the barrel", k_angles[a]);
        CHECK(apart(fwd(S.v.aim[1].q), along) < 1e-6, "%.0f degrees: held in two hands, off their line", k_angles[a]);
        CHECK(apart(fwd(aim_untipped(1)), along) < 1e-6, "an angle was taken out that is not in it");
    }
    play();
    S.steady = 0;
}

/* ── the menu's row ── */

static double g_now = 5000.0;
static VrMenuView g_v;

static void frame(const VrControls *c)
{
    g_now += 1.0 / 72.0;
    vr_core_set_controls(c, g_now);
    vr_core_menu_view(&g_v);
}

enum { K_A, K_RGRIP, K_UP, K_DOWN, K_LEFT, K_RIGHT, K_STICKS };
static void tap(int k)
{
    VrControls c;

    memset(&c, 0, sizeof c);
    if (k == K_A) c.a = 1;
    if (k == K_RGRIP) c.squeeze[1] = 1.0f;
    if (k == K_UP) c.stick_y[1] = 1.0f;
    if (k == K_DOWN) c.stick_y[1] = -1.0f;
    if (k == K_LEFT) c.stick_x[1] = -1.0f;
    if (k == K_RIGHT) c.stick_x[1] = 1.0f;
    if (k == K_STICKS) c.stick_click[0] = c.stick_click[1] = 1;
    frame(&c);
    memset(&c, 0, sizeof c);
    frame(&c);
    frame(&c);
}

static int row_of(const char *label)
{
    int i;
    for (i = 0; i < g_v.n; i++)
        if (!strcmp(g_v.label[i], label))
            return i;
    return -1;
}
static const char *value_of(const char *label)
{
    int i = row_of(label);
    return i >= 0 ? g_v.value[i] : "(no such row)";
}
static int go_to(const char *label)
{
    int k, at = row_of(label);
    if (at < 0)
        return 0;
    for (k = 0; k < 2 * VR_MENU_ROWS && g_v.sel != at; k++)
        tap(g_v.sel < at ? K_DOWN : K_UP);
    return g_v.sel == at;
}

static void check_menu(const char *conf)
{
    VrControls c;
    char line[256];
    FILE *fp;
    int k, found = 0;

    play();
    S.gun_angle = 0.0;
    memset(&c, 0, sizeof c);
    frame(&c);
    tap(K_STICKS);
    CHECK(vr_core_menu_open(), "the menu did not open");
    for (k = 0; k < 72; k++)
        frame(&c);
    for (k = 0; k < 20 && strcmp(g_v.title, "Weapons"); k++)
        tap(K_RGRIP);
    CHECK(!strcmp(g_v.title, "Weapons"), "no Weapons page (at %s)", g_v.title);
    CHECK(go_to("Gun angle"), "no Gun angle row");
    k = row_of("Gun angle");
    CHECK(k >= 0 && g_v.ctl[k] == VR_CTL_SLIDER, "Gun angle is not a slider");
    CHECK(!strcmp(value_of("Gun angle"), "0\xB0"), "it starts at %s", value_of("Gun angle"));
    tap(K_RIGHT);
    CHECK(!strcmp(value_of("Gun angle"), "+1\xB0"), "a step up reads %s", value_of("Gun angle"));
    tap(K_LEFT);
    tap(K_LEFT);
    CHECK(!strcmp(value_of("Gun angle"), "-1\xB0"), "two steps down read %s", value_of("Gun angle"));
    for (k = 0; k < 60; k++)
        tap(K_LEFT);
    CHECK(S.gun_angle == -45.0, "it stops at %.1f, not -45", S.gun_angle);
    for (k = 0; k < 110; k++)
        tap(K_RIGHT);
    CHECK(S.gun_angle == 45.0, "it stops at %.1f, not 45", S.gun_angle);
    CHECK(go_to("Page defaults"), "no Page defaults");
    tap(K_A);
    CHECK(S.gun_angle == 0.0, "Page defaults left it at %.1f", S.gun_angle);
    CHECK(go_to("Gun angle"), "no Gun angle row");
    for (k = 0; k < 17; k++)
        tap(K_LEFT);
    tap(K_STICKS);
    CHECK(!vr_core_menu_open(), "the menu did not close");

    fp = fopen(conf, "r");
    CHECK(fp != NULL, "nothing kept in %s", conf);
    while (fp && fgets(line, sizeof line, fp))
        found |= !strncmp(line, "vr_gun_angle=-17", 16);
    if (fp)
        fclose(fp);
    CHECK(found, "vr_gun_angle=-17 is not in vr_menu.conf");
}

int main(int argc, char **argv)
{
    char dir[512], conf[600];
    FILE *fp;

    snprintf(dir, sizeof dir, "%s", argc > 1 ? argv[1] : "vr_gun_angle_user");
    MKDIR(dir);
    snprintf(conf, sizeof conf, "%s/vr_menu.conf", dir);
    put_env("RECOMP_USER_DIR", dir);
    put_env("RECOMP_VR_SINGLE_PASS", "1");
    put_env("RECOMP_VR_MENU_LIVE", "0");

    /* Read back at a start, and one past the end held to it. */
    if (!(fp = fopen(conf, "w")))
        return 1;
    fputs(argc > 2 ? "vr_gun_angle=-300\n" : "vr_gun_angle=-17\n", fp);
    fclose(fp);
    vr_core_set_enabled(1);
    CHECK(S.gun_angle == (argc > 2 ? -45.0 : -17.0), "read back as %.1f", S.gun_angle);
    CHECK(g_def.gun_angle == 0.0, "its default is %.1f", g_def.gun_angle);

    check_aim();
    check_place();
    check_scope();
    check_kept();
    check_flick();
    check_two_hands();
    check_menu(conf);
    fprintf(stderr, g_bad ? "vr_gun_angle: %d FAILED\n" : "vr_gun_angle: all passed\n", g_bad);
    return g_bad != 0;
}
