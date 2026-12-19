/* US lift, Linux. Link just the hooks under test, using synthetic guest RAM.
 * cc -O2 -ffunction-sections -fdata-sections -Isrc/recomp -Ixboxrecomp/include \
 *    scripts/test_quest_pause.c -Wl,--gc-sections -lm -o /tmp/test_quest_pause
 */
#include <assert.h>
#define TS2_TEST_PAUSE 1
#include "../src/recomp_manual.c"

static uint32_t ram[0x800000 / 4];
ptrdiff_t g_xbox_mem_offset;
static int frozen, steps, views;
static float yaw, pitch;

int xbox_vr_menu_redrawing(void) { return frozen; }
int xbox_vr_enabled(void) { return 0; }
int xbox_vr_active(void) { return 0; }
void xbox_vr_set_camera_lift(float lift) { (void)lift; }
void xbox_vr_hold_pad(int held) { assert(!held); }
void xbox_vr_head_angles(float *y, float *p) { *y = yaw; *p = pitch; }
void xbox_vr_set_camera_from_head(int on) { assert(on); views++; }

int recomp_config_bool(const char *env, const char *key, int fallback)
{
    (void)env;
    (void)key;
    return fallback;
}

static void step(void) { steps++; }

static void camera(void)
{
    uint32_t forward = ts2_vr_player() + 0x108;
    assert(fabsf(TS2_MEMF(forward + 8) + 1) < 0.00001f);
}

static void draw(void)
{
    /* The level's arena swap in sub_000E9F90. */
    uint32_t at = k_ts2_entities.pool_base, old = TS2_MEM32(at);
    TS2_MEM32(at) = TS2_MEM32(at + 4);
    TS2_MEM32(at + 4) = old;
    if (frozen) {
        assert(TS2_MEM32(at) == 0x20000);
        assert(!TS2_MEM32(k_ts2_frame_clock.ticks));
        assert(!TS2_MEM32(k_ts2_frame_clock.delta));
        assert(!TS2_MEMF(k_ts2_frame_clock.ticks_f));
        assert(!TS2_MEMF(k_ts2_frame_clock.delta_f));
    }
    ts2_world_step(step, 1);
    ts2_world_step(step, 4);
    ts2_world_step(step, 8);
}

int main(void)
{
    const Ts2FrameClock *c = &k_ts2_frame_clock;
    uint32_t p = 0x10000, cam = 0x18000, at = k_ts2_entities.pool_base, saved[3];
    g_xbox_mem_offset = (ptrdiff_t)ram;
    TS2_MEM32(k_ts2_vr.players) = g_ts2_vr_body_player = p;
    TS2_MEM32(k_ts2_vr.player_count) = 1;
    TS2_MEM32(p + TS2P_CHR) = 0x14000;
    TS2_MEM32(k_ts2_vr.camera) = TS2_MEM32(p + 8) = cam;
    TS2_MEMF(k_ts2_vr.ticks) = 1;
    TS2_MEM32(k_ts2_scene.level) = 41;
    assert(ts2_vr_playing());
    TS2_MEM32(p + TS2P_STATE) = 9;
    assert(!ts2_vr_playing());
    g_ts2_vr_scene = 2;
    assert(ts2_vr_playing());
    g_ts2_vr_scene = 0;
    TS2_MEM32(k_ts2_scene.level) = 20;
    assert(ts2_vr_playing());
    TS2_MEM32(p + TS2P_STATE) = 0;

    /* Open the VR menu immediately after closing TS2's pause screen. */
    g_ts2_level_ran = 1;
    g_ts2_level_streak = 1;
    assert(!ts2_pause_warmed(p, 1));
    g_ts2_level_streak = 61;
    assert(ts2_pause_warmed(p, 1) && ts2_pause_ready());
    g_ts2_frame_pause_menu = 1;
    g_ts2_level_streak = 0;
    assert(!ts2_pause_warmed(p, 0) && !ts2_pause_ready());
    g_ts2_frame_pause_menu = 0;
    g_ts2_pause_menu = 3;
    g_ts2_level_streak = 1;
    assert(ts2_pause_warmed(p, 1) && ts2_pause_ready());
    g_ts2_pause_menu = 0;
    TS2_MEM32(p + TS2P_STATE) = 9;
    assert(!ts2_pause_ready());
    TS2_MEM32(p + TS2P_STATE) = 0;
    assert(!ts2_pause_warmed(p + 0x1000, 1));
    g_ts2_level_streak = 61;
    assert(ts2_pause_warmed(p, 1));
    g_ts2_level_ran = 0;
    g_ts2_level_streak = 0;
    assert(!ts2_pause_warmed(p, 0) && !ts2_pause_warmed(p, 1));

    for (int paced = 0; paced < 2; paced++) {
        TS2_MEM32(at) = 0x30000;
        TS2_MEM32(at + 4) = 0x20000;
        steps = 0;
        g_ts2_draw_only = paced;
        if (paced)
            ts2_level_frame(draw, &k_ts2_entities, c);
        frozen = 1;
        for (int i = 0; i < 1000; i++) {
            uint32_t ticks = i ? 1 : 3;
            TS2_MEM32(c->ticks_total) = 60 + ticks;
            TS2_MEM32(c->ticks) = TS2_MEM32(c->delta) = ticks;
            TS2_MEMF(c->ticks_f) = TS2_MEMF(c->delta_f) = (float)ticks;
            g_ts2_draw_only = 0;
            ts2_level_frame(draw, &k_ts2_entities, c);
            assert(!steps && TS2_MEM32(c->ticks_total) == 60 && ts2_vr_playing());
        }
        yaw = 3.14159265f;
        pitch = 0;
        TS2_MEMF(p + 0x110) = 1;
        ts2_camera_update(camera);
        assert(TS2_MEMF(p + 0x110) == 1 && TS2_MEMF(p + 0x108) == 0);
        TS2_MEM32(cam + 0x21C) = 8;
        assert(!ts2_pause_camera(saved));
        TS2_MEM32(cam + 0x21C) = 0;
        frozen = g_ts2_draw_only = 0;
        ts2_level_frame(draw, &k_ts2_entities, c);
        assert(steps == 3 && TS2_MEM32(at) == 0x30000);
    }
    assert(views == 2);
    puts("Quest pause and Robot Factory camera checks passed");
    return 0;
}
