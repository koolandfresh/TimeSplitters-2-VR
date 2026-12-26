/*
 * vr_pad_hold -- a press is not lost between the title's steps, on the VR
 * core alone: no game, no headset, no renderer.
 *
 * A title drawn at the headset's rate steps its world 60 times a second and
 * reads its pad every frame, the frames that only draw too. It finds a new
 * press by comparing a read with the one before, and only a step acts on it.
 * So with the pad held in the frames that only draw (xbox_vr_hold_pad):
 *
 *   - every press is new to exactly one step, whenever it comes: the reload
 *     button, a tap of the next weapon, and a button of a gamepad beside
 *     the controllers
 *   - held or not, a step reads the sticks and triggers as they are now
 *   - without the hold, the same presses are lost: the test can tell
 *   - the VR menu is never held out of its rest, nor an old press given
 *     again after it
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

typedef struct {
    uint16_t buttons;
    uint8_t  analog[8];
    int16_t  sticks[4];
} Pad;

enum { P_RELOAD, P_NEXT, P_GAMEPAD, PRESSES };
static const char *const k_press[PRESSES] = { "reload", "next weapon", "a gamepad's button" };

/* The title's read, with a gamepad's own state under the controllers'. */
static Pad pad_read(int gamepad)
{
    Pad p;
    memset(&p, 0, sizeof p);
    if (gamepad)
        p.buttons = 0x0020;
    xbox_vr_pad_merge(&p.buttons, p.analog, p.sticks);
    return p;
}

static int is_down(const Pad *p, int press)
{
    switch (press) {
    case P_RELOAD:  return p->analog[3] > 60;           /* Y, the reload's default */
    case P_NEXT:    return (p->buttons & 0x0008) != 0;  /* the d-pad's right */
    default:        return (p->buttons & 0x0020) != 0;
    }
}

/* One press, 80 ms long, `when` of a twentieth of a second into a run whose
 * first step is `phase` of a step away: the steps that find it new. */
static int steps_that_see(int press, double hz, double when, double phase, int hold)
{
    static double base = 1000.0;
    double t, at, owed = phase, frame = 1.0 / hz;
    int n, was = 0, seen = 0, drew_only = 0;

    memset(&S.c, 0, sizeof S.c);
    memset(S.pulse_until, 0, sizeof S.pulse_until);
    S.mode = XBOX_VR_MODE_STEREO;
    S.active = 1;
    S.menu_open = 0;
    S.a_was = S.a_consumed = 0;
    xbox_vr_hold_pad(0);
    base += 10.0;
    at = 0.2 + when * 0.05;
    for (n = 0; n * frame < 0.8; n++) {
        VrControls c;
        int down, step;
        Pad p;

        t = n * frame;
        owed += frame * 60.0;
        step = owed >= 1.0 || drew_only;    /* never two frames without a step */
        if (step)
            owed -= 1.0;
        drew_only = !step;
        xbox_vr_hold_pad(hold && !step);

        down = t >= at && t < at + 0.08;
        memset(&c, 0, sizeof c);
        c.b = press == P_RELOAD && down;
        c.a = press == P_NEXT && down;
        c.stick_y[0] = n & 1 ? 1.0f : -1.0f;
        c.trigger[1] = n & 1 ? 1.0f : 0.0f;
        vr_core_set_controls(&c, base + t);

        p = pad_read(press == P_GAMEPAD && down);
        if (step) {
            seen += is_down(&p, press) && !was;
            CHECK((p.sticks[1] > 0) == (n & 1) && (p.analog[7] > 60) == (n & 1),
                  "%.0f Hz: a step read an old stick or trigger", hz);
        }
        was = is_down(&p, press);
    }
    xbox_vr_hold_pad(0);
    return seen;
}

static void check_presses(void)
{
    static const double k_hz[] = { 60.0, 72.0, 80.0, 90.0, 120.0, 144.0 };
    int i, press, k;

    for (i = 0; i < (int)(sizeof k_hz / sizeof k_hz[0]); i++)
        for (press = 0; press < PRESSES; press++) {
            int lost[2] = { 0, 0 };
            for (k = 0; k < 500; k++) {
                double when = (k + 0.5) / 500.0, phase = k * 0.618033988749895;
                int seen;
                phase -= floor(phase);
                seen = steps_that_see(press, k_hz[i], when, phase, 1);
                CHECK(seen <= 1, "%.0f Hz: %s seen %d times", k_hz[i], k_press[press], seen);
                lost[1] += !seen;
                lost[0] += !steps_that_see(press, k_hz[i], when, phase, 0);
            }
            printf("%3.0f Hz, %-18s of 500 presses lost: %3d without the hold, %d with it\n", k_hz[i],
                   k_press[press], lost[0], lost[1]);
            CHECK(!lost[1], "%.0f Hz: %s lost %d times in 500", k_hz[i], k_press[press], lost[1]);
            if (k_hz[i] > 60.0)
                CHECK(lost[0] > 0, "%.0f Hz: nothing lost without the hold: the test shows nothing", k_hz[i]);
        }
}

static void check_menu(void)
{
    VrControls c;
    Pad p;

    /* A button down as the menu opens in a held frame: the menu's pad is at
     * rest, not the last one read. */
    S.mode = XBOX_VR_MODE_STEREO;
    S.active = 1;
    memset(&c, 0, sizeof c);
    c.b = 1;
    vr_core_set_controls(&c, 9000.0);
    xbox_vr_hold_pad(0);
    p = pad_read(0);
    CHECK(is_down(&p, P_RELOAD), "no press to check with");
    xbox_vr_hold_pad(1);
    S.menu_open = 1;
    S.buttons = 0;
    memset(S.analog, 0, sizeof S.analog);
    p = pad_read(0);
    CHECK(!is_down(&p, P_RELOAD), "a held press reached the title under the menu");

    /* The same with the paused world drawn behind it, then the menu closed
     * and a held frame first. */
    S.menu_open = 0;
    vr_core_set_controls(&c, 9000.1);
    xbox_vr_hold_pad(0);
    (void)pad_read(0);
    S.menu_open = S.menu_redraw = 1;
    p = pad_read(0);
    CHECK(!is_down(&p, P_RELOAD), "the paused world's frames read a press");
    S.menu_open = S.menu_redraw = 0;
    memset(&c, 0, sizeof c);
    vr_core_set_controls(&c, 9000.2);
    xbox_vr_hold_pad(1);
    p = pad_read(0);
    CHECK(!is_down(&p, P_RELOAD), "a press from before the menu came back after it");
    xbox_vr_hold_pad(0);

    /* The headset off: the gamepad as it is, never held. */
    S.active = 0;
    xbox_vr_hold_pad(1);
    p = pad_read(1);
    CHECK(is_down(&p, P_GAMEPAD), "a gamepad was held with the headset off");
    p = pad_read(0);
    CHECK(!is_down(&p, P_GAMEPAD), "a gamepad was held with the headset off");
    xbox_vr_hold_pad(0);
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : "vr_pad_hold_user";

    /* Its own settings folder, never the player's. */
    MKDIR(dir);
    put_env("RECOMP_USER_DIR", dir);
    put_env("RECOMP_VR_SINGLE_PASS", "1");
    put_env("RECOMP_VR_MENU_LIVE", "0");
    vr_core_set_enabled(1);

    check_presses();
    check_menu();
    if (g_bad) {
        fprintf(stderr, "%d failed\n", g_bad);
        return 1;
    }
    printf("vr_pad_hold: ok\n");
    return 0;
}
