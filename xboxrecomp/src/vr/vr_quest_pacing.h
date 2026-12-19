/* Quest pacing decisions shared with the headless tests. Times in seconds. */
#ifndef VR_QUEST_PACING_H
#define VR_QUEST_PACING_H

typedef struct {
    int active;
    double until;
} VrPressure;

static inline void vr_pressure_event(VrPressure *p, int warning, double now, double cooldown)
{
    if (p->active && !warning)
        p->until = now + cooldown;
    p->active = warning;
}

static inline int vr_pressure_held(VrPressure p, double now)
{
    return p.active || now < p.until;
}

static inline int vr_clock_request(int setting, int automatic, int warm)
{
    return setting == 4 ? (warm && automatic > 2 ? 2 : automatic) : setting;
}

/* At 120 Hz keep some CPU reserve for alternating world and draw
 * costs. Downshift to level 1 only with deep headroom. Heat takes
 * precedence. Other refresh rates keep the original thresholds. */
static inline int vr_cpu_can_lower(int level, double hz, double ms, double budget, int warm)
{
    double fraction = hz >= 119.0 && level == 2 && !warm ? 0.30 : 0.45;
    return ms > 0.0 && ms < budget * fraction;
}

/* Consecutive-frame thresholds miss bursts interleaved with cheap draws.
 * Count three expensive draws in six, ignoring isolated hitches. */
static inline unsigned vr_busy_window(unsigned history, double ms, double budget)
{
    return ((history << 1) | (ms > budget * 0.85 && ms < 100.0)) & 63u;
}

static inline int vr_busy_burst(unsigned history)
{
    int n = 0;
    while (history) {
        history &= history - 1;
        n++;
    }
    return n >= 3;
}

static inline int vr_auto_sharpen(float scale, int stereo, int pressure)
{
    return stereo && !pressure && scale > 0.0f && scale < 0.99f;
}

/* Only bypass a long backoff after a run of cheap frames even at the
 * estimated cost of drawing the entire eye. Restart after every rise. */
static inline int vr_clear_samples(int count, double whole_ms, double target_ms, int pressure)
{
    if (pressure || !(whole_ms > 0.0 && whole_ms < 0.85 * target_ms))
        return 0;
    return count < 24 ? count + 1 : 24;
}

/* Auto uses the measured game-frame budget, including the half-rate
 * SpaceWarp case. Keep the high-density centre, use at most Medium, and
 * wait for sustained headroom before increasing peripheral detail. */
typedef struct {
    int level, busy, clear, settle;
} VrAutoFoveation;

static inline int vr_foveation_step(VrAutoFoveation *a, double gpu_ms, double budget_ms,
                                    float scale, int pressure)
{
    if (!(gpu_ms > 0.0 && gpu_ms < 100.0 && budget_ms > 0.0))
        return a->level;
    if (a->settle > 0) {
        a->settle--;
        return a->level;
    }
    int busy = pressure || gpu_ms > budget_ms * (a->level ? 0.93 : 0.83) ||
               (scale > 0 && scale < (a->level ? 0.89f : 0.96f));
    int clear = !pressure && gpu_ms < budget_ms * 0.68 && scale >= 0.99f;
    a->busy = busy && a->level < 2 ? a->busy + 1 : 0;
    a->clear = clear && a->level > 0 ? a->clear + 1 : 0;
    if (a->busy >= (pressure ? 3 : 8) || a->clear >= 120) {
        a->level += busy ? 1 : -1;
        a->busy = a->clear = 0;
        a->settle = 24;
    }
    return a->level;
}

/* The first measured GPU frame arrives after we have submitted more work.
 * Start known heavy 120 Hz levels at 90% if the selected floor allows.
 * Leave the normal controller in charge as soon as timings arrive. */
static inline int vr_entry_level(int level, int deepest, int even, double hz)
{
    if (even && hz >= 119.0 && level < 2 && level < deepest)
        return deepest < 2 ? deepest : 2;
    return level;
}

/* The menu panel has its own layer. A paused world behind it can keep
 * using a partial scene just like play. Screenshots still need the full eye. */
static inline int vr_menu_needs_full_scene(int open, int redraw, int shot)
{
    return open && (!redraw || shot);
}

/* A small projected lens needs fewer pixels than one held at the eye.
 * A dead band at each boundary keeps a steady hand in one tier. */
static inline double vr_scope_fraction(double size_over_distance, double previous)
{
    if (size_over_distance > (previous == 0.375 ? 0.21 : 0.25))
        return 0.375;
    if (size_over_distance > (previous == 0.1875 ? 0.14 : 0.11))
        return 0.28125;
    return 0.1875;
}

/* When the glows are the only light pass, a half-size image needs a
 * separate depth reduction and a full-screen composite. Small glows are
 * cheaper and crisper drawn directly. */
static inline int vr_dense_glows(int dense, float cover)
{
    return cover > (dense ? 0.80f : 1.05f);
}

#endif
