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
 * The user folder is a fresh one (RECOMP_USER_DIR), so nothing kept from
 * the player's own runs is read or written.
 */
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

int main(int argc, char **argv)
{
    char dir[512], path[600], line[256];
    FILE *fp;
    int lock, defs, found;
    char was[VR_MENU_VALUE + 1], was_sw[VR_MENU_VALUE + 1];

    /* A fresh user folder beside the test, its rows all shown. */
    snprintf(dir, sizeof dir, "%s", argc > 1 ? argv[1] : "vr_menu_lock_user");
    MKDIR(dir);
    snprintf(path, sizeof path, "%s/vr_menu.conf", dir);
    remove(path);
    put_env("RECOMP_USER_DIR", dir);
    put_env("RECOMP_VR_MENU_ADVANCED", "1");

    vr_core_set_enabled(1);
    rest();
    press(K_STICKS);
    CHECK(vr_core_menu_open(), "the menu did not open");
    /* Half a second from opening nothing acts: A on RESUME, where it
     * opens, does not close it yet. */
    press(K_A);
    CHECK(vr_core_menu_open(), "A just after opening closed the menu");
    CHECK(go_to_page("Graphics"), "no GRAPHICS page (at %s)", g_v.title);
    for (found = 0; found < 36; found++)
        rest();                         /* past the half second */
    /* The rows this checks are among those folded away at first: opened
     * by their sections' buttons, which then read "Show fewer". */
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

    if (g_bad) {
        fprintf(stderr, "vr_menu_lock: %d check(s) failed\n", g_bad);
        return 1;
    }
    printf("vr_menu_lock: ok (lock, its colour, held changes, defaults, kept, no accidental changes, "
           "choices show what is set)\n");
    return 0;
}
