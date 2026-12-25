/*
 * vr_menu_lock -- the VR menu's PAGE LOCK and PAGE DEFAULTS, driven as a
 * player drives them: the Touch controllers' sticks, A and the grips, into
 * the VR core alone (src/vr/vr_core.c), with the menu read back as it would
 * be drawn (vr_core_menu_view). No game, no headset, no renderer.
 *
 * So that a setting is not changed by accident (as heat haze was), two
 * buttons in the bar over every page: PAGE LOCK (amber while locked; nothing on
 * the page changes until it is pressed again) and PAGE DEFAULTS (every
 * setting on the page back to its default, unless the page is locked). This
 * checks, on the GRAPHICS page:
 *
 *   - both buttons are there, first under the page's tabs, in the bar of
 *     page actions that does not scroll
 *   - a row changes while the page is unlocked
 *   - locked, the lock reads Unlock page and is amber, PAGE DEFAULTS shows Locked, and
 *     neither the stick nor A changes a row, nor PAGE DEFAULTS anything
 *   - another page is not locked by it
 *   - unlocked, PAGE DEFAULTS puts back the rows changed (HEAT HAZE to VR,
 *     the default) and says how many on its button
 *   - the lock is kept with the menu's choices when it closes
 *     (vr_page_locks2 in vr_menu.conf)
 *
 * And the guards against changing a row by accident: nothing acts for half
 * a second after the menu opens, and only a firm push to the side changes a
 * value -- not a light one, a diagonal one, or one with the stick clicked in.
 *
 * And a choice's control highlights the option that is set, as its value
 * and the right-hand column say, all the way round (TEXTURE FILTER and SNAP
 * TURN once always showed 16x and Off).
 *
 * And the stick and the pointer: a stick takes the menu from a hand that
 * still points at it, through its shake and a slow drift, until the hand
 * swings somewhere else or a trigger is pulled, which itself changes
 * nothing; and the pointer's aim, steadied, shakes less than the hand and
 * still arrives where it points.
 *
 * The user folder is a fresh one (RECOMP_USER_DIR), so nothing kept from
 * the player's own runs is read or written.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vr_internal.h"
#include "vr_quest_pacing.h"

#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#include <unistd.h>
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

static double g_now = 10.0;
static VrMenuView g_v;

/* One headset frame with these controls, then the menu as it is now. */
static void frame(const VrControls *c)
{
    g_now += 1.0 / 72.0;
    vr_core_set_controls(c, g_now);
    vr_core_menu_view(&g_v);
}

static void rest(void)
{
    VrControls c;
    memset(&c, 0, sizeof c);
    frame(&c);
    frame(&c);
}

/* A press and its release. */
enum { K_A, K_B, K_RGRIP, K_UP, K_DOWN, K_LEFT, K_RIGHT, K_STICKS };
static void press(int k)
{
    VrControls c;
    memset(&c, 0, sizeof c);
    switch (k) {
    case K_A:      c.a = 1; break;
    case K_B:      c.b = 1; break;
    case K_RGRIP:  c.squeeze[1] = 1.0f; break;
    case K_UP:     c.stick_y[1] = 1.0f; break;
    case K_DOWN:   c.stick_y[1] = -1.0f; break;
    case K_LEFT:   c.stick_x[1] = -1.0f; break;
    case K_RIGHT:  c.stick_x[1] = 1.0f; break;
    case K_STICKS: c.stick_click[0] = c.stick_click[1] = 1; break;
    }
    frame(&c);
    rest();
}

/* One stick held for `frames` frames, then let go. */
static void hold(int s, float x, float y, int click, int frames)
{
    VrControls c;
    memset(&c, 0, sizeof c);
    c.stick_x[s] = x;
    c.stick_y[s] = y;
    c.stick_click[s] = click;
    while (frames-- > 0)
        frame(&c);
    rest();
}

/* Every row's value, to see that nothing changed. */
static char g_was[VR_MENU_ROWS][VR_MENU_VALUE + 1];
static void keep_values(void)
{
    int i;
    for (i = 0; i < VR_MENU_ROWS; i++)
        snprintf(g_was[i], sizeof g_was[i], "%s", i < g_v.n ? g_v.value[i] : "");
}
static int changed_row(void)
{
    int i;
    for (i = 0; i < g_v.n; i++)
        if (strcmp(g_was[i], g_v.value[i]))
            return i;
    return -1;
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

/* The highlight to the row called `label`, by the stick, as a player would. */
static int go_to(const char *label)
{
    int k, at = row_of(label);

    if (at < 0)
        return 0;
    for (k = 0; k < 2 * VR_MENU_ROWS && g_v.sel != at; k++)
        press(g_v.sel < at ? K_DOWN : K_UP);
    return g_v.sel == at;
}

/* The highlighted choice row `label`, stepped right `steps` times: at each
 * step its control's option is its value and the right-hand column's. */
static void check_choice_follows(const char *label, int steps)
{
    int r, s;

    for (s = 0; s <= steps; s++) {
        r = row_of(label);
        if (r < 0) {
            CHECK(0, "no %s row", label);
            return;
        }
        CHECK(g_v.ctl[r] == VR_CTL_CHOICE && g_v.cur[r] >= 0 && g_v.cur[r] < g_v.nopt[r] &&
              !strcmp(g_v.opt[r][g_v.cur[r]], g_v.value[r]),
              "%s shows %s, set %s (step %d)", label,
              g_v.cur[r] >= 0 && g_v.cur[r] < g_v.nopt[r] ? g_v.opt[r][g_v.cur[r]] : "nothing",
              g_v.value[r], s);
        CHECK(!strcmp(g_v.about_now, g_v.value[r]), "%s: the column says %s, the row %s",
              label, g_v.about_now, g_v.value[r]);
        if (s < steps)
            press(K_RIGHT);
    }
}

/* PAGE LOCK: its label says what a press does (Lock page, Unlock page). */
static int lock_row(void)
{
    int i = row_of("Lock page");
    return i >= 0 ? i : row_of("Unlock page");
}
static int locked_now(void)
{
    int i = lock_row();
    return i >= 0 && g_v.on[i];
}
static int go_to_lock(void)
{
    int k, at = lock_row();

    if (at < 0)
        return 0;
    for (k = 0; k < 2 * VR_MENU_ROWS && g_v.sel != at; k++)
        press(g_v.sel < at ? K_DOWN : K_UP);
    return g_v.sel == at;
}

/* Every folded section on this page opened by its "Show N more" button,
 * as a player opens them; how many were opened back. */
static int unfold_all(void)
{
    int n = 0, k, i;

    for (k = 0; k < 16; k++) {
        for (i = 0; i < g_v.n; i++)
            if (g_v.place[i] == VR_PLACE_MORE && !strncmp(g_v.label[i], "Show ", 5) &&
                strncmp(g_v.label[i], "Show fewer", 10))
                break;
        if (i >= g_v.n)
            break;
        if (!go_to(g_v.label[i]))
            break;
        press(K_A);
        n++;
    }
    return n;
}

static int go_to_page(const char *title)
{
    int k;
    for (k = 0; k < 20 && strcmp(g_v.title, title); k++)
        press(K_RGRIP);
    return !strcmp(g_v.title, title);
}

static void check_quest_pacing(void)
{
    VrAutoFoveation auto_fov = { 0 };
    VrPressure heat = { 0 };
    int i, clear = 0;
    for (i = 0; i < 7; i++)
        CHECK(vr_foveation_step(&auto_fov, 18, 16.67, 1, 0) == 0, "short load spike");
    CHECK(vr_foveation_step(&auto_fov, 18, 16.67, 1, 0) == 1, "initial foveation");
    for (i = 0; i < 200; i++)
        vr_foveation_step(&auto_fov, 13, 16.67, 0.85f, 0);
    CHECK(auto_fov.level == 2, "low-resolution pressure or Medium limit");
    for (i = 0; i < 200; i++)
        vr_foveation_step(&auto_fov, 9, 16.67, 1, 1);
    CHECK(auto_fov.level == 2, "thermal pressure");
    for (i = 0; i < 120; i++)
        vr_foveation_step(&auto_fov, 9, 16.67, 1, 0);
    CHECK(auto_fov.level == 1, "gradual foveation recovery");
    for (i = 0; i < 144; i++)
        vr_foveation_step(&auto_fov, 9, 16.67, 1, 0);
    CHECK(auto_fov.level == 0, "recovered full detail");
    CHECK(!vr_dense_glows(1, 0.6f) && vr_dense_glows(0, 1.25f) &&
          !vr_dense_glows(0, 0.95f) && vr_dense_glows(1, 0.95f), "glow overdraw thresholds");
    CHECK(vr_scope_fraction(0.23, 0.375) == 0.375 && vr_scope_fraction(0.23, 0.1875) == 0.28125 &&
          vr_scope_fraction(0.09, 0.28125) == 0.1875, "scope resolution hysteresis");
    vr_pressure_event(&heat, 1, 1.0, 20.0);
    CHECK(vr_pressure_held(heat, 90.0), "active warning timed out");
    vr_pressure_event(&heat, 0, 90.0, 20.0);
    CHECK(vr_pressure_held(heat, 109.9) && !vr_pressure_held(heat, 110.0), "thermal cooldown");
    CHECK(vr_clock_request(4, 3, 1) == 2 && vr_clock_request(4, 3, 0) == 3 &&
          vr_clock_request(3, 2, 1) == 3 && vr_clock_request(4, 1, 1) == 1, "Auto clock limits");
    CHECK(!vr_cpu_can_lower(2,120,6.8,16.67,0) && vr_cpu_can_lower(2,120,4,16.67,0) &&
          vr_cpu_can_lower(2,120,6.8,16.67,1) && vr_cpu_can_lower(3,120,6.8,16.67,0) &&
          vr_cpu_can_lower(2,90,6.8,16.67,0), "120 Hz CPU reserve and thermal override");
    unsigned busy = 0;
    for (i = 0; i < 6; ++i)
        busy = vr_busy_window(busy, i % 2 ? 14.5 : 6, 16.67);
    CHECK(vr_busy_burst(busy) && !vr_busy_burst(1) && !vr_busy_burst(5) &&
          !vr_busy_window(32, 120, 16.67), "burst detection and isolated stalls");
    for (i = 0; i < 6; ++i)
        busy = vr_busy_window(busy, 3, 8.33);
    CHECK(!busy, "old CPU load expired");
    CHECK(vr_entry_level(0, 3, 1, 120) == 2 && vr_entry_level(3, 3, 1, 120) == 3 &&
          vr_entry_level(0, 1, 1, 120) == 1 &&
          vr_entry_level(0, 0, 1, 120) == 0 && vr_entry_level(0, 3, 0, 120) == 0 &&
          vr_entry_level(0, 3, 1, 90) == 0, "heavy entry respects refresh and resolution limits");
    CHECK(!vr_menu_needs_full_scene(1, 1, 0) && vr_menu_needs_full_scene(1, 1, 1) &&
          vr_menu_needs_full_scene(1, 0, 0) && !vr_menu_needs_full_scene(0, 0, 0),
          "only tracked pauses without a screenshot may scale the scene behind the panel");
    CHECK(vr_auto_sharpen(0.90f, 1, 0) && !vr_auto_sharpen(0.90f, 1, 1) &&
          !vr_auto_sharpen(1.0f, 1, 0) && !vr_auto_sharpen(0.90f, 0, 0), "Auto sharpening");
    for (i = 0; i < 24; ++i)
        clear = vr_clear_samples(clear, 10.0, 13.3, 0);
    CHECK(clear == 24 && !vr_clear_samples(clear, 12.0, 13.3, 0) &&
          !vr_clear_samples(clear, 10.0, 13.3, 1), "resolution recovery needs spare capacity");
}

/* A flat panel 1.555 m across, a metre ahead; the right hand at the middle,
 * aimed by these angles (radians; right and down are negative). */
static void point(double yaw, double pitch)
{
    VrPose at, aim[2];
    int ok[2] = { 0, 1 };

    memset(&at, 0, sizeof at);
    at.q.w = 1.0;
    at.p.z = -1.0;
    memset(aim, 0, sizeof aim);
    aim[0].q.w = 1.0;
    aim[1].q = q_mul(q_from_yaw(yaw), q_axis_angle(v3(1, 0, 0), pitch));
    vr_core_menu_aim(&at, 1.555f, 1.555f * VR_MENU_H / VR_MENU_W, 0.0f, aim, ok);
}

static void point_for(double yaw, double pitch, double shake, int frames)
{
    VrControls c;
    int i;

    memset(&c, 0, sizeof c);
    for (i = 0; i < frames; i++) {
        point(yaw + (i & 1 ? shake : -shake), pitch + (i & 2 ? shake : -shake));
        frame(&c);
    }
}

static void check_stick_and_pointer(void)
{
    VrControls c;
    int i, sel, moved = 0, seen = 0;
    float lo = 1e9f, hi = -1e9f, x;

    CHECK(vr_core_menu_open(), "the menu is not open for the pointer");
    point_for(0.0, 0.0, 0.0, 40);
    CHECK(g_v.ptr_on, "the hand points at the panel and there is no dot");

    /* The aim: steadied, a shake of 0.3 degrees each way is well under half
     * itself at the dot, and a new aim is reached. */
    for (i = 0; i < 60; i++) {
        point(i & 1 ? 0.0052 : -0.0052, 0.0);
        memset(&c, 0, sizeof c);
        frame(&c);
        if (i >= 20) {
            if (g_v.ptr_x < lo) lo = g_v.ptr_x;
            if (g_v.ptr_x > hi) hi = g_v.ptr_x;
        }
    }
    CHECK(hi - lo < 0.4f * 2.0f * 0.0052f / 1.555f * VR_MENU_W, "the dot shakes by %.1f", (double)(hi - lo));
    point_for(0.10, 0.0, 0.0, 40);
    x = (float)((0.5 - tan(0.10) / 1.555) * VR_MENU_W);
    CHECK(g_v.ptr_x > x - 1.0f && g_v.ptr_x < x + 1.0f, "the dot is at %.1f, not %.1f", (double)g_v.ptr_x, (double)x);
    point_for(0.0, 0.0, 0.0, 40);

    /* The stick, with the hand still pointing: each push moves one row and
     * the highlight stays there while the hand shakes and drifts. */
    keep_values();
    for (i = 0; i < 6; i++) {
        sel = g_v.sel;
        memset(&c, 0, sizeof c);
        c.stick_y[0] = i < 3 ? -1.0f : 1.0f;
        point(0.0, 0.0);
        frame(&c);
        moved += g_v.sel != sel;
        sel = g_v.sel;
        point_for(0.0, 0.0, 0.012, 30);
        CHECK(g_v.sel == sel, "the hand's shake took the highlight from the stick");
        CHECK(!g_v.ptr_on, "the dot is there while the stick has the menu");
    }
    CHECK(moved == 6, "the stick moved the highlight %d times of 6 while pointed at", moved);
    sel = g_v.sel;
    for (i = 0; i < 360; i++) {             /* 8 degrees in five seconds */
        point(0.14 * i / 360.0, 0.0);
        memset(&c, 0, sizeof c);
        frame(&c);
        seen |= g_v.ptr_on;
    }
    CHECK(!seen && g_v.sel == sel, "a slow drift brought the pointer back");

    /* A trigger brings it back and does nothing more. */
    memset(&c, 0, sizeof c);
    c.trigger[1] = 1.0f;
    point(0.14, 0.0);
    frame(&c);
    CHECK(vr_core_menu_open() && changed_row() < 0, "the pull that brings the pointer back acted");
    point_for(0.14, 0.0, 0.0, 3);
    CHECK(g_v.ptr_on, "a trigger did not bring the pointer back");

    /* So does pointing somewhere else. */
    memset(&c, 0, sizeof c);
    c.stick_y[1] = -1.0f;
    point(0.14, 0.0);
    frame(&c);
    point_for(0.14, 0.0, 0.0, 5);
    CHECK(!g_v.ptr_on, "the stick did not take the menu again");
    point_for(-0.10, 0.10, 0.0, 20);
    CHECK(g_v.ptr_on, "pointing somewhere else did not bring the pointer back");
    CHECK(changed_row() < 0, "%s changed", g_v.label[changed_row()]);
}

int main(int argc, char **argv)
{
    char dir[512], path[600], line[256];
    FILE *fp;
    int lock, defs, found;
    static const char *const scales[] = { "0.25x", "0.5x", "1x", "1.5x", "2x" };
    float taken = 2, health = 2;
    char was[VR_MENU_VALUE + 1], was_sw[VR_MENU_VALUE + 1];

    check_quest_pacing();
    /* A fresh user folder beside the test, its rows all shown. */
    snprintf(dir, sizeof dir, "%s", argc > 1 ? argv[1] : "vr_menu_lock_user");
    MKDIR(dir);
    snprintf(path, sizeof path, "%s/vr_menu.conf", dir);
    remove(path);
    put_env("RECOMP_USER_DIR", dir);
    put_env("RECOMP_VR_MENU_ADVANCED", "1");
    put_env("RECOMP_VR_SINGLE_PASS", "1");
    put_env("RECOMP_VR_MENU_LIVE", "0");
    put_env("RECOMP_VR_POINTER_STEADY", "60");

    fp = fopen(path, "w");
    if (!fp)
        return 1;
    fputs("title_damage_taken=4\ntitle_enemy_health=99\n", fp);
    fclose(fp);
#ifndef _WIN32
    /* A settings file imported from adb can be read but not overwritten. */
    CHECK(chmod(path, 0444) == 0, "setting up read-only import");
#endif
    vr_core_set_enabled(1);
#ifndef _WIN32
    CHECK(access(path, W_OK) == 0, "menu did not adopt read-only settings");
#endif
    xbox_vr_play_choice("HEALTH", "DAMAGE TAKEN", &taken, scales, 5);
    xbox_vr_play_choice("HEALTH", "ENEMY HEALTH", &health, scales, 5);
    CHECK(taken == 4 && health == 2, "valid choice lost or invalid choice failed to use default");
    rest();
    press(K_STICKS);
    CHECK(vr_core_menu_open(), "the menu did not open");
    CHECK(!xbox_vr_menu_redrawing(), "redraw before a level is ready");
    /* Half a second from opening nothing acts: A on RESUME, where it
     * opens, does not close it yet. */
    press(K_A);
    CHECK(vr_core_menu_open(), "A just after opening closed the menu");
    CHECK(go_to_page("Graphics"), "no GRAPHICS page (at %s)", g_v.title);
    for (found = 0; found < 36; found++)
        rest();                         /* past the half second */
    /* The rows this checks are among those folded away at first: opened
     * by their sections' buttons, which then read "Show fewer". */
    CHECK(row_of("Last gameplay") >= 0 && row_of("Dynamic resolution") >= 0,
          "frame information or dynamic resolution hidden");
    CHECK(row_of("Heat haze") < 0, "HEAT HAZE is not folded away at first");
    CHECK(unfold_all() >= 1, "no \"Show N more\" button on GRAPHICS");
    CHECK(row_of("Show fewer") >= 0, "an opened section has no \"Show fewer\" button");

    /* The two buttons, first under the tabs, side by side. */
    lock = lock_row();
    defs = row_of("Page defaults");
    CHECK(lock == 1 && defs == 2, "the buttons are rows %d and %d, not 1 and 2", lock, defs);
    CHECK(lock >= 0 && g_v.ctl[lock] == VR_CTL_BUTTON && defs >= 0 && g_v.ctl[defs] == VR_CTL_BUTTON,
          "the two are not buttons");
    CHECK(defs >= 0 && !g_v.section[defs][0], "PAGE DEFAULTS has a heading: not beside PAGE LOCK");
    CHECK(!locked_now() && lock == row_of("Lock page"), "PAGE LOCK starts locked");
    CHECK(lock >= 0 && !g_v.tint[lock], "PAGE LOCK is coloured while unlocked");
    CHECK(lock >= 0 && g_v.place[lock] == VR_PLACE_ACTIONS && g_v.place[defs] == VR_PLACE_ACTIONS,
          "PAGE LOCK and PAGE DEFAULTS are not in the bar of page actions");

    /* A choice's control shows the option that is set, as the value and the
     * right-hand column do, all the way round its options. */
    CHECK(go_to("Foveation"), "no FOVEATION row");
    CHECK(row_of("Foveation") >= 0 && g_v.nopt[row_of("Foveation")] == 5, "Auto foveation missing");
    check_choice_follows("Foveation", 5);
    CHECK(go_to("Sharpening"), "no SHARPENING row");
    CHECK(row_of("Sharpening") >= 0 && g_v.nopt[row_of("Sharpening")] == 4, "Auto sharpening missing");
    check_choice_follows("Sharpening", 4);
    CHECK(go_to("Texture filter"), "no TEXTURE FILTER row");
    check_choice_follows("Texture filter", 5);       /* round to Off again */

    /* Unlocked: HEAT HAZE and SPACEWARP change. */
    CHECK(!strcmp(value_of("Heat haze"), "VR"), "HEAT HAZE starts %s, not VR", value_of("Heat haze"));
    CHECK(go_to("Heat haze"), "no HEAT HAZE row");
    press(K_RIGHT);
    CHECK(!strcmp(value_of("Heat haze"), "Game"), "HEAT HAZE did not change (%s)", value_of("Heat haze"));
    snprintf(was_sw, sizeof was_sw, "%s", value_of("SpaceWarp"));
    CHECK(go_to("SpaceWarp"), "no SPACEWARP row");
    press(K_A);
    CHECK(strcmp(value_of("SpaceWarp"), was_sw) != 0, "SPACEWARP did not change (%s)", was_sw);

    /* Locked: nothing changes. */
    CHECK(go_to_lock(), "PAGE LOCK cannot be reached");
    press(K_A);
    lock = lock_row();
    CHECK(locked_now() && lock == row_of("Unlock page"), "PAGE LOCK did not lock");
    CHECK(lock >= 0 && g_v.tint[lock] && ((g_v.tint[lock] >> 16) & 0xFF) > ((g_v.tint[lock] >> 8) & 0xFF) &&
          ((g_v.tint[lock] >> 8) & 0xFF) > 2 * (g_v.tint[lock] & 0xFF),
          "locked, PAGE LOCK is not amber (%06X)", lock >= 0 ? (unsigned)g_v.tint[lock] : 0u);
    CHECK(!strcmp(value_of("Page defaults"), "Locked"), "locked, PAGE DEFAULTS shows %s",
          value_of("Page defaults"));
    CHECK(go_to("Heat haze"), "HEAT HAZE cannot be reached while locked");
    press(K_RIGHT);
    press(K_LEFT);
    press(K_A);
    CHECK(!strcmp(value_of("Heat haze"), "Game"), "locked, HEAT HAZE changed to %s", value_of("Heat haze"));
    snprintf(was, sizeof was, "%s", value_of("SpaceWarp"));
    CHECK(go_to("SpaceWarp"), "SPACEWARP cannot be reached while locked");
    press(K_A);
    press(K_RIGHT);
    CHECK(!strcmp(value_of("SpaceWarp"), was), "locked, SPACEWARP changed to %s", value_of("SpaceWarp"));
    CHECK(go_to("Page defaults"), "PAGE DEFAULTS cannot be reached");
    press(K_A);
    CHECK(!strcmp(value_of("Heat haze"), "Game"), "locked, PAGE DEFAULTS put HEAT HAZE back");

    /* Another page is its own: COMFORT is not locked by GRAPHICS's lock. */
    CHECK(go_to_page("Comfort"), "no COMFORT page");
    CHECK(!locked_now(), "COMFORT is locked too");
    snprintf(was, sizeof was, "%s", value_of("Snap turn"));
    CHECK(go_to("Snap turn"), "no SNAP TURN row");
    check_choice_follows("Snap turn", 4);           /* round to where it was */
    press(K_RIGHT);
    CHECK(strcmp(value_of("Snap turn"), was) != 0, "SNAP TURN did not change on an unlocked page");
    press(K_LEFT);

    CHECK(go_to_page("Rules"), "no Rules page");
    CHECK(go_to("Page defaults"), "no Rules defaults button");
    press(K_A);
    CHECK(taken == 2 && health == 2, "Rules defaults did not restore 1x");

    /* Unlocked: PAGE DEFAULTS puts them back. */
    CHECK(go_to_page("Graphics"), "back to GRAPHICS");
    CHECK(go_to_lock(), "PAGE LOCK cannot be reached");
    press(K_A);
    CHECK(!locked_now(), "PAGE LOCK did not unlock");
    CHECK(go_to("Page defaults"), "PAGE DEFAULTS cannot be reached");
    press(K_A);
    CHECK(!strcmp(value_of("Heat haze"), "VR"), "PAGE DEFAULTS left HEAT HAZE at %s", value_of("Heat haze"));
    /* HEAT HAZE and SPACEWARP, and the preset where SPACEWARP changed by
     * hand made it Custom and this machine has a preset of its own. */
    CHECK(atoi(value_of("Page defaults")) >= 2 && strstr(value_of("Page defaults"), " changed"),
          "PAGE DEFAULTS says %s, not 2 or more changed", value_of("Page defaults"));
    CHECK(!strcmp(value_of("SpaceWarp"), was_sw), "PAGE DEFAULTS left SPACEWARP at %s, not %s",
          value_of("SpaceWarp"), was_sw);
    CHECK(!strcmp(g_v.label[g_v.sel], "Page defaults"), "the highlight moved to %s", g_v.label[g_v.sel]);

    /* Toggled by accident no more: a light push held a second, a push that
     * is as much up as sideways, and a push with the stick clicked in
     * change nothing; a firm push to the side does. */
    CHECK(go_to("Heat haze"), "HEAT HAZE cannot be reached");
    keep_values();
    hold(1, 0.7f, 0.0f, 0, 72);
    CHECK(changed_row() < 0, "a light push (0.7) changed %s", g_v.label[changed_row()]);
    hold(0, -0.7f, 0.0f, 0, 72);
    CHECK(changed_row() < 0, "a light push on the left stick changed %s", g_v.label[changed_row()]);
    keep_values();
    hold(1, 0.9f, 0.9f, 0, 1);
    CHECK(changed_row() < 0, "a diagonal push changed %s", g_v.label[changed_row()]);
    CHECK(go_to("Heat haze"), "HEAT HAZE cannot be reached");
    keep_values();
    hold(1, 1.0f, 0.0f, 1, 1);
    CHECK(changed_row() < 0, "a push with the stick clicked in changed %s", g_v.label[changed_row()]);
    hold(1, 0.9f, 0.2f, 0, 1);
    CHECK(!strcmp(value_of("Heat haze"), "Game"), "a firm push did not change HEAT HAZE (%s)",
          value_of("Heat haze"));
    press(K_LEFT);
    CHECK(!strcmp(value_of("Heat haze"), "VR"), "HEAT HAZE did not go back (%s)", value_of("Heat haze"));

    check_stick_and_pointer();
    vr_core_menu_aim(&(VrPose){ { 0, 0, 0, 1 }, { 0, 0, 0 } }, 0, 0, 0,
                     (VrPose[2]){ { { 0, 0, 0, 1 }, { 0, 0, 0 } }, { { 0, 0, 0, 1 }, { 0, 0, 0 } } },
                     (int[2]){ 0, 0 });

    /* Saving a preset must hit disk even without a later close event. */
    CHECK(go_to("Save these to slot 1"), "cannot reach the preset save button");
#ifndef _WIN32
    if (geteuid() != 0) {
        CHECK(chmod(dir, 0555) == 0, "making settings directory read-only");
        press(K_A);
        CHECK(!strcmp(value_of("Save these to slot 1"), "Save failed"), "write failure was hidden");
        CHECK(chmod(dir, 0755) == 0, "restoring settings directory");
        vr_core_menu_keep();            /* failed save stays dirty for the next opportunity */
        CHECK(vr_core_menu_stored("vr_perf_slot1") != NULL, "failed save was not retried");
    }
#endif
    press(K_A);
    CHECK(!strcmp(value_of("Save these to slot 1"), "Saved"), "preset save did not confirm");
    found = 0;
    if ((fp = fopen(path, "r")) != NULL) {
        while (fgets(line, sizeof line, fp))
            if (!strncmp(line, "vr_perf_slot1=", 14))
                found = 1;
        fclose(fp);
    }
    CHECK(found, "slot 1 missing on disk while the menu was still open");

    /* Locked again and closed: the lock is kept. */
    CHECK(go_to_lock(), "PAGE LOCK cannot be reached");
    press(K_A);
    press(K_B);
    CHECK(!vr_core_menu_open(), "B did not close the menu");
    found = 0;
    if ((fp = fopen(path, "r")) != NULL) {
        while (fgets(line, sizeof line, fp))
            if (!strncmp(line, "vr_page_locks2=", 15))
                found = atoi(line + 15);
        fclose(fp);
    }
    CHECK(found == 16, "vr_menu.conf keeps vr_page_locks2=%d, not 16 (GRAPHICS alone)", found);

    vr_core_set_multiview(1);
    xbox_vr_set_mode(XBOX_VR_MODE_STEREO);
    xbox_vr_menu_allow_redraw(1);
    for (int pass = 0; pass < 4; pass++) {
        put_env("RECOMP_VR_MENU_LIVE", pass == 2 ? "1" : "0");
        xbox_vr_set_title_menu(pass == 0);   /* transient after TS2 pause closes */
        if (pass == 3)
            xbox_vr_set_mode(XBOX_VR_MODE_SCREEN);
        g_now += 1;
        rest();
        press(K_STICKS);
        CHECK(vr_core_menu_open(), "pause case %d failed to open", pass);
        CHECK(xbox_vr_menu_redrawing() == (pass < 2), "wrong redraw state %d", pass);
        CHECK(vr_core_menu_live() == (pass == 2) && !!g_v.live == (pass == 2),
              "wrong network flag %d", pass);
        if (pass == 1) {
            xbox_vr_menu_allow_redraw(0);
            xbox_vr_menu_allow_redraw(1);
            CHECK(!xbox_vr_menu_redrawing(), "lost readiness should latch until close");
        }
        g_now += 1;
        rest();
        press(K_B);
        CHECK(!vr_core_menu_open() && !xbox_vr_menu_redrawing(), "stuck pause %d", pass);
    }

    if (g_bad) {
        fprintf(stderr, "vr_menu_lock: %d check(s) failed\n", g_bad);
        return 1;
    }
    printf("vr_menu_lock: ok (lock, its colour, held changes, defaults, kept, no accidental changes, "
           "choices show what is set)\n");
    return 0;
}
