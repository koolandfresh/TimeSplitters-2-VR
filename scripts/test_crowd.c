/* cc -Wall -Werror -o /tmp/test_crowd scripts/test_crowd.c -lm && /tmp/test_crowd */
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
static unsigned char ram[0x500000];
#define TS2_MEM32(a) (*(uint32_t *)&ram[a])
#define TS2_MEMF(a) (*(float *)&ram[a])
static int ts2_vr_ok(uint32_t a, uint32_t n) { return a && a < sizeof ram && n <= sizeof ram - a; }
#include "../src/ts2_crowd.h"

static uint32_t object(int i) { return 0x200000u + 0x400u * (uint32_t)i; }
static void match(const float *at, int n)
{
    memset(ram, 0, sizeof ram);
    TS2_MEM32(0x4A46F0) = 1;
    TS2_MEM32(0x358234) = 1 + (uint32_t)n;
    TS2_MEM32(0x497100) = 0x100000;
    TS2_MEM32(0x100008) = 0x101000;
    TS2_MEMF(0x101324) = TS2_MEMF(0x101330) = 60.0f;
    TS2_MEM32(0x4AD80C) = 3;
    for (int i = 0; i < n; i++) {
        uint32_t p = 0x300000u + 0x1400u * (uint32_t)i;
        TS2_MEM32(0x4B1F24 + 4 * i) = p;
        TS2_MEM32(p + 0x13D0) = object(i);
        TS2_MEM32(object(i) + 0x44) = 1;
        TS2_MEMF(object(i) + 0x58) = at[i];
    }
}
static int simple(int i) { return (TS2_MEM32(object(i) + 0x1C) & CROWD_SIMPLE) != 0; }

int main(void)
{
    static const float at[8] = {14, 3, 9, 7, 4, 12, 20, 6.5f};
    int n;

    match(at, 8);
    ts2_crowd_detail();             /* 3 and 4 m away: the nearest two; the rest simple */
    for (int i = 0; i < 8; i++)
        assert(simple(i) == (at[i] >= 5));

    match(at + 5, 3);               /* a small match: untouched */
    ts2_crowd_detail();
    for (int i = 0; i < 3; i++)
        assert(!simple(i));

    { static const float far_all[6] = {14, 13, 12, 11, 10, 9};
      match(far_all, 6);
      ts2_crowd_detail();           /* two stay detailed however far */
      for (int i = n = 0; i < 6; i++) n += simple(i);
      assert(n == 4 && !simple(5) && !simple(4)); }

    { static const float close[6] = {1, 2, 3, 4, 4.5f, 30};
      match(close, 6);
      ts2_crowd_detail();           /* everyone near stays detailed */
      assert(simple(5) && !simple(0) && !simple(4)); }

    match(at, 8);                   /* no simple model, carrying, Story, scope, split screen */
    TS2_MEM32(object(0) + 0x44) = 0;
    TS2_MEM32(object(2) + 0x1C8) = 1;
    ts2_crowd_detail();
    assert(!simple(0) && !simple(2) && simple(3));
    for (int k = 0; k < 3; k++) {
        match(at, 8);
        if (k == 0) TS2_MEM32(0x4AD80C) = 4;
        if (k == 1) TS2_MEMF(0x101324) = 20.0f;
        if (k == 2) TS2_MEM32(0x4A46F0) = 2;
        ts2_crowd_detail();
        for (int i = 0; i < 8; i++)
            assert(!simple(i));
    }
    { float d[3] = {8, 8.5f, 8.4f}; unsigned char was[3] = {0, 1, 1}, now[3];
      ts2_crowd_choose(d, was, now, 3);     /* a slightly nearer one does not take over */
      assert(!now[0] && now[1] && now[2]);
      d[0] = 7.2f;
      ts2_crowd_choose(d, was, now, 3);
      assert(now[0]); }
    puts("crowd: all passed");
    return 0;
}
