/* US lift, Linux. Exercise the real player and camera hooks with guest RAM.
 * cc -O2 -ffunction-sections -fdata-sections -Isrc/recomp -Ixboxrecomp/include \
 *    scripts/test_turret.c -Wl,--gc-sections -lm -o /tmp/test_turret
 */
#include <assert.h>
void xbox_D3D8SetWorldUnchanged(int on);
#include "../src/recomp_manual.c"

static uint32_t ram[0x800000 / 4];
ptrdiff_t g_xbox_mem_offset;
static float head_yaw, head_pitch, turn, dot_yaw, dot_pitch;
static int dots, cameras;
static const uint32_t p = 0x10000, cam = 0x18000;
static int close_to(float a, float b) { return fabsf(a - b) < 0.0001f; }

int xbox_vr_menu_redrawing(void) { return 0; }
int xbox_vr_head_crouched(void) { return 0; }
int xbox_vr_active(void) { return 1; }
int xbox_vr_enabled(void) { return 0; } /* skip renderer callbacks */
void xbox_vr_head_angles(float *y, float *v) { *y = head_yaw; *v = head_pitch; }
float xbox_vr_take_turn(void) { float t = turn; turn = 0; return t; }
void xbox_vr_set_camera_lift(float lift) { (void)lift; }
void xbox_vr_set_camera_from_head(int on) { assert(on); cameras++; }
void xbox_vr_set_mounted_sight(int on, float yaw, float pitch)
{
    dots = on;
    dot_yaw = yaw;
    dot_pitch = pitch;
}

static void draw(void)
{
    assert(close_to(TS2_MEMF(p + TS2P_FORWARD), sinf(head_yaw) * cosf(head_pitch)));
    assert(close_to(TS2_MEMF(p + TS2P_FORWARD + 4), sinf(head_pitch)));
    assert(close_to(TS2_MEMF(p + TS2P_FORWARD + 8), cosf(head_yaw) * cosf(head_pitch)));
}

int main(void)
{
    g_xbox_mem_offset = (ptrdiff_t)ram;
    TS2_MEM32(k_ts2_vr.players) = TS2_MEM32(k_ts2_vr.current) = g_ts2_vr_body_player = p;
    TS2_MEM32(k_ts2_vr.player_count) = 1;
    TS2_MEM32(p + TS2P_CHR) = 0x14000;
    TS2_MEM32(k_ts2_vr.camera) = TS2_MEM32(p + 8) = cam;
    TS2_MEMF(k_ts2_vr.ticks) = 1;
    TS2_MEM32(p + TS2P_STATE) = 7;
    assert(!ts2_turret_stick(p));
    g_turret_control = 1;
    for (int state = 0; state <= 14; state++) {
        TS2_MEM32(p + TS2P_STATE) = state;
        assert(ts2_turret_stick(p) == (state == 7));
    }
    TS2_MEM32(p + TS2P_STATE) = 7;
    ts2_turret_move(p, 0.09f, 0.09f, 1);
    assert(TS2_MEMF(p + TS2P_YAW) == 0 && TS2_MEMF(p + TS2P_PITCH) == 0);
    for (int i = 0; i < 60; i++)
        ts2_turret_move(p, 1, 0, 0.5f);
    ts2_turret_move(p, 0, 1, 2);
    assert(close_to(TS2_MEMF(p + TS2P_YAW), 300));
    assert(close_to(TS2_MEMF(p + TS2P_PITCH), 3));
    g_turret_invert = 1;
    g_turret_speed = 200;
    ts2_turret_move(p, 0, 1, 2);
    ts2_turret_move(p, 1, 1, 0);
    g_ts2_draw_only = 1;
    ts2_turret_move(p, -1, 1, 1);
    g_ts2_draw_only = 0;
    TS2_MEMF(p + TS2P_FORWARD + 8) = 1;
    /* Head movements can change the camera, never the player's aim. */
    for (int i = -3; i <= 3; i++) {
        head_yaw = (float)i;
        head_pitch = i * 0.25f;
        turn = 0.5f;
        ts2_vr_head_view(p);
        assert(!turn && !g_ts2_vr_body_yaw);
        ts2_camera_update(draw);
        assert(TS2_MEMF(p + TS2P_FORWARD + 8) == 1);
        assert(TS2_MEMF(p + TS2P_FORWARD) == 0 && TS2_MEMF(p + TS2P_FORWARD + 4) == 0);
        ts2_turret_sight();
        assert(dots && close_to(dot_yaw, 300 * 0.017453292f) && close_to(dot_pitch, -3 * 0.017453292f));
    }
    assert(cameras == 7);
    TS2_MEM32(p + TS2P_STATE) = 0;
    ts2_turret_sight();
    assert(!dots);
    turn = 0.5f;
    ts2_vr_head_view(p);
    assert(close_to(TS2_MEMF(p + TS2P_YAW), 3.5f * 57.29578f));
    TS2_MEM32(p + TS2P_STATE) = 7;
    g_turret_control = 0;
    head_pitch = 0.2f;
    ts2_vr_head_view(p);
    assert(close_to(TS2_MEMF(p + TS2P_PITCH), head_pitch * 57.29578f));
    /* Getting on: the game's angles are left alone, whichever the control,
     * and the camera still follows the head. */
    TS2_MEM32(p + TS2P_STATE) = 6;
    for (int stick = 0; stick < 2; stick++) {
        g_turret_control = stick;
        ts2_vr_set_view(p, 123, -7);
        head_yaw = 1.0f + stick;
        g_ts2_vr_body_yaw = 0;
        ts2_vr_head_view(p);
        assert(TS2_MEMF(p + TS2P_YAW) == 123 && TS2_MEMF(p + TS2P_PITCH) == -7);
        ts2_camera_update(draw);
        ts2_turret_sight();
        assert(!dots && !ts2_turret_stick(p));
    }
    assert(cameras == 9);
    puts("Mounted stick, free look, sight and dismount checks passed");
    return 0;
}
