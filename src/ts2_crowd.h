/* Crowded Arcade matches on the headset: fewer full-detail characters.
 *
 * The game gives most characters a simple model for the distance (about 30
 * draws against about 80) and swaps to it past 15 metres from the camera
 * (sub_00142390 marks the character, sub_00043F80 sets its flag, and
 * sub_00153F90 swaps the model as the next step begins). In an open arena
 * with the most bots nearly everyone is nearer than that, and the headset's
 * GPU time follows the number of draws. So with a crowd about, the nearest
 * CROWD_DETAILED characters, and anyone within CROWD_NEAR metres, stay as
 * they are and the others take their simple models now. It only ever adds to
 * the game's own choice: a character it already made simple stays simple, and
 * one with no simple model, or carrying something, is left alone. Story,
 * split screen, a small match and a zoomed scope are the game's own. */
enum { CROWD_MIN = 5, CROWD_DETAILED = 2, CROWD_MAX = 32, CROWD_SIMPLE = 0x2000000 };
#define CROWD_NEAR 5.0f
/* A character that is detailed counts as this much nearer, so two at the same
 * distance do not take turns. */
#define CROWD_KEEP 1.0f

/* d: distances, below zero for a character that has no choice; was: who was
 * detailed last time. Fills detailed[] and returns how many are not. */
static int ts2_crowd_choose(const float *d, const unsigned char *was, unsigned char *detailed, int n)
{
    unsigned char taken[CROWD_MAX] = {0};
    float key[CROWD_MAX];
    int i, k, simple = 0;

    for (i = 0; i < n; i++) {
        key[i] = d[i] - (was[i] ? CROWD_KEEP : 0.0f);
        detailed[i] = d[i] < 0.0f || key[i] < CROWD_NEAR;
        taken[i] = d[i] < 0.0f;
    }
    for (k = 0; k < CROWD_DETAILED; k++) {
        int best = -1;

        for (i = 0; i < n; i++)
            if (!taken[i] && (best < 0 || key[i] < key[best]))
                best = i;
        if (best < 0)
            break;
        taken[best] = detailed[best] = 1;
    }
    for (i = 0; i < n; i++)
        simple += !detailed[i];
    return simple;
}

static void ts2_crowd_detail(void)
{
    static unsigned char was[CROWD_MAX];
    static unsigned passes, near_sum, far_sum, ours_sum;
    uint32_t object[CROWD_MAX], first = TS2_MEM32(0x4A46F0), count = TS2_MEM32(0x358234);
    uint32_t player = TS2_MEM32(0x497100), mode = TS2_MEM32(0x4AD80C), cam;
    unsigned char detailed[CROWD_MAX];
    float d[CROWD_MAX];
    int i, n, able = 0, far = 0, ours;

    if (first != 1 || count > CROWD_MAX || count < first + CROWD_MIN || mode == 4 || mode == 5 ||
        !ts2_vr_ok(player, 0x10))
        return;
    cam = TS2_MEM32(player + 8);
    if (!ts2_vr_ok(cam, 0x334) || TS2_MEMF(cam + 0x324) < TS2_MEMF(cam + 0x330))
        return;
    n = (int)(count - first);
    for (i = 0; i < n; i++) {
        uint32_t p = TS2_MEM32(0x4B1F20 + 4u * (first + (uint32_t)i));
        uint32_t o = ts2_vr_ok(p, 0x13D4) ? TS2_MEM32(p + 0x13D0) : 0;
        float x, y, z;

        d[i] = -1.0f;
        object[i] = 0;
        if (!ts2_vr_ok(o, 0x1CC) || !TS2_MEM32(o + 0x44) || TS2_MEM32(o + 0x1C8) ||
            (TS2_MEM32(p + 0x128C) & 0x10))
            continue;
        able++;
        if (TS2_MEM32(o + 0x1C) & CROWD_SIMPLE) {
            far++;
            continue;
        }
        x = TS2_MEMF(cam + 0x27C) - TS2_MEMF(o + 0x58);
        y = TS2_MEMF(cam + 0x280) - TS2_MEMF(o + 0x5C);
        z = TS2_MEMF(cam + 0x284) - TS2_MEMF(o + 0x60);
        d[i] = sqrtf(x * x + y * y + z * z);
        object[i] = o;
    }
    ours = ts2_crowd_choose(d, was, detailed, n);
    for (i = 0; i < n; i++) {
        was[i] = object[i] && detailed[i];
        if (object[i] && !detailed[i])
            TS2_MEM32(object[i] + 0x1C) |= CROWD_SIMPLE;
    }
    near_sum += (unsigned)(able - far - ours);
    far_sum += (unsigned)far;
    ours_sum += (unsigned)ours;
    if (++passes == 600) {
        fprintf(stderr, "[TS2-VR] crowd: of the bots with a simple model, a frame: %.1f detailed, "
                "%.1f simple by the game's distance, %.1f simple for the crowd\n",
                near_sum / 600.0, far_sum / 600.0, ours_sum / 600.0);
        passes = near_sum = far_sum = ours_sum = 0;
    }
}
