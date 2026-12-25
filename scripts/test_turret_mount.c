/* Built by test_turret_mount.py. The turret's own update (sub_0015F800) and
 * the player's turn onto it (sub_001460D0) are this build's lifted code. */
#include <assert.h>
#include "../src/recomp_manual.c"

static uint32_t ram[0x800000 / 4];
ptrdiff_t g_xbox_mem_offset;
int use_pressed;
void run_object(uint32_t object);
void run_getting_on(void);

static float head_yaw, head_pitch;
static const uint32_t player = 0x700000, body = 0x701000, gun = 0x704000,
                      state = 0x705000, model = 0x706000, offset = 0x706200, kind = 0x707000,
                      chars = 0x708000, input = 0x70A000;

int xbox_vr_active(void) { return 1; }
void xbox_vr_head_angles(float *y, float *v) { *y = head_yaw; *v = head_pitch; }
float xbox_vr_take_turn(void) { return 0; }

/* Steps to state 7, or 0. sway: the head keeps moving. old: the head's
 * angles written over the game's while getting on. */
static int get_on(float yaw, float pitch, int stick, int sway, int old)
{
    memset((char *)ram + player, 0, 0x10000);
    g_ts2_vr_body_player = 0;
    g_turret_control = stick;
    TS2_MEM32(k_ts2_vr.players) = TS2_MEM32(k_ts2_vr.current) = player;
    TS2_MEM32(k_ts2_vr.player_count) = 1;
    TS2_MEMF(k_ts2_vr.ticks) = 1;
    TS2_MEM32(0x34889C) = 1;
    TS2_MEM32(0x4A46F0) = 1;                /* people */
    TS2_MEM32(0x356668) = chars;
    TS2_MEM32(chars + 0x13D0) = body;
    TS2_MEM32(0x4AE668) = input;
    TS2_MEMF(0x497138) = 200;               /* degrees a second: yaw, pitch */
    TS2_MEMF(0x49713C) = 100;
    TS2_MEM32(body + 0x128) = player;
    TS2_MEM32(body + 0x124) = chars;
    TS2_MEM32(player + 0x1BC) = body;
    TS2_MEM32(player + 0x20) = 1;           /* its use button */
    TS2_MEM32(gun + 0x124) = state;
    TS2_MEM32(gun + 0x3C) = kind;
    TS2_MEM32(kind) = model;
    TS2_MEM32(model + 0x68) = offset;
    TS2_MEMF(offset + 4) = 1;
    TS2_MEMF(gun + 0x74) = 30;
    TS2_MEMF(gun + 0x60) = 1;
    TS2_MEM32(state + 0xC) = 4;             /* idle */
    TS2_MEM32(state + 0x74) = kind + 0x100;
    TS2_MEMF(state + 0x30) = -40;           /* its stops */
    TS2_MEMF(state + 0x34) = 20;

    head_yaw = yaw;
    head_pitch = pitch;
    ts2_vr_head_view(player);               /* takes the body's heading */
    g_ts2_vr_body_yaw = 0;
    ts2_vr_head_view(player);
    use_pressed = 1;
    run_object(gun);
    use_pressed = 0;
    assert(TS2_MEM32(player + TS2P_STATE) == 6 && TS2_MEM32(state + 0xC) == 5);
    for (int n = 1; n <= 300; n++) {
        if (sway) {
            head_yaw = yaw + 0.3f * sinf(n * 0.2f);
            head_pitch = pitch + 0.2f * cosf(n * 0.3f);
        }
        if (old)
            ts2_vr_set_view(player, head_yaw * 57.29578f, head_pitch * 57.29578f);
        else
            ts2_vr_head_view(player);
        run_getting_on();
        for (int k = 0; k < 3; k++)         /* the player's update moves the body with it */
            TS2_MEM32(body + 0x58 + 4 * k) = TS2_MEM32(player + 0xF0 + 4 * k);
        run_object(gun);
        if (TS2_MEM32(player + TS2P_STATE) == 7) {
            assert(TS2_MEM32(state + 0xC) == 6);
            return n;
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    FILE *f = fopen(argv[1], "rb");
    int most = 0, starts = 0, stuck = 0;

    assert(argc == 2 && f && fread(ram, 1, sizeof ram, f) == sizeof ram);
    fclose(f);
    g_xbox_mem_offset = (ptrdiff_t)ram;
    for (int stick = 0; stick < 2; stick++)
        for (int sway = 0; sway < 2; sway++)
            for (int yaw = -180; yaw < 180; yaw += 7)
                for (int pitch = -80; pitch <= 80; pitch += 8) {
                    float y = yaw * 0.017453292f, v = pitch * 0.017453292f;
                    int n = get_on(y, v, stick, sway, 0);
                    if (!n)
                        printf("stuck: yaw %d pitch %d stick %d sway %d\n", yaw, pitch, stick, sway);
                    assert(n);
                    if (n > most) most = n;
                    stuck += !get_on(y, v, stick, sway, 1);
                    starts++;
                }
    assert(most <= 60 && stuck > starts / 2);
    printf("Got on from all %d starts, in %d steps at most; %d never did with the head's angles written over\n",
           starts, most, stuck);
    return 0;
}
