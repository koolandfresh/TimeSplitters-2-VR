/* Bigger MapMaker maps.
 *
 * The editor stops a map at 3500 on the memory estimate its meter shows
 * (sub_00114FB0). The estimate is not a buffer's size; it kept the original
 * console's 64 MB safe, and a mixed map meets it at about 42 tiles, with
 * points at a sixth of theirs. The tiles' cost is counted here at seven
 * tenths, so a map can be 5000 of the old measure.
 *
 * What does have a size, and is never checked by the game: the level's
 * points (2400), links (4400) and item spots (1000), copied tile by tile
 * from the pad files (sub_0012E430). The meter's own table has some tiles'
 * points and links too low and leaves spots out. So the true counts are
 * kept here, feed the same meter, and are looked at again as a map loads.
 *
 * Every console of a System Link game needs a build with this in it to play
 * a map past the old limit. */
#ifndef TS2_MAPSIZE_H
#define TS2_MAPSIZE_H

#define TS2_MAP_OLD 3500u
#define TS2_MAP_NEW 5000u

/* By tile type: points, links (with one for each doorway pad, tied to the
 * next tile's as the level loads) and item spots; the most any tile set has
 * (scripts/test_mapsize.py works them out from the disc). */
static const uint8_t k_ts2_map_tiles[30][3] = {
    {4,5,2}, {3,4,1}, {3,4,1}, {8,14,4}, {7,9,4}, {15,22,6},
    {24,38,11}, {20,38,7}, {20,38,4}, {4,6,1}, {11,18,3}, {31,51,12},
    {21,44,9}, {32,61,14}, {6,11,0}, {11,18,3}, {21,44,9}, {5,8,1},
    {7,12,3}, {12,24,0}, {34,59,12}, {25,46,8}, {33,54,12}, {32,55,13},
    {30,58,12}, {26,47,9}, {27,58,6}, {16,19,6}, {17,26,5}, {95,136,33}
};
/* The links leave twenty for teleports. */
static const uint32_t k_ts2_map_most[3] = { 2400, 4380, 1000 };

static void ts2_map_count(uint32_t type, uint32_t sum[3])
{
    int k;
    for (k = 0; type < 30 && k < 3; k++)
        sum[k] += k_ts2_map_tiles[type][k];
}

/* The fullest of the three, on the meter's scale: over 3500 exactly when
 * one of them is over its size. */
static uint32_t ts2_map_share(const uint32_t sum[3])
{
    uint32_t most = 0, s;
    int k;
    for (k = 0; k < 3; k++) {
        s = (sum[k] * TS2_MAP_OLD + k_ts2_map_most[k] - 1) / k_ts2_map_most[k];
        most = s > most ? s : most;
    }
    return most;
}

/* The chunks of a saved map (as ts2_mj_save writes them) counted. 0: no
 * tiles found in it, for the game to judge. */
static int ts2_map_saved(const uint8_t *b, uint32_t size, uint32_t sum[3])
{
#define TS2_MAP32(p) ((uint32_t)(p)[0] | (uint32_t)(p)[1] << 8 | (uint32_t)(p)[2] << 16 | (uint32_t)(p)[3] << 24)
    uint32_t at = 8, n = 0;
    memset(sum, 0, 3 * sizeof sum[0]);
    if (size < 16 || TS2_MAP32(b) != 0x01324626u)
        return 0;
    while (at + 8 <= size) {
        uint32_t tag = TS2_MAP32(b + at), len = TS2_MAP32(b + at + 4), end;
        if ((tag & 0xFFFFFF00u) != 0x01324600u || (tag & 0xFF) == 0x29 || len > size - at - 8)
            break;
        at += 8;
        end = at + len;
        if ((tag & 0xFF) == 0x28)
            while (at + 20 <= end) {            /* a tile, then its items */
                ts2_map_count(TS2_MAP32(b + at), sum);
                n++;
                at += 20 + 12 * ((uint32_t)b[at + 10] | (uint32_t)b[at + 11] << 8);
            }
        at = end;
    }
    return n > 0;
#undef TS2_MAP32
}

/* The meter's sum: the placed tiles first, then the held one's, each a list
 * in eax (sub_00114E80, called only from sub_00114FB0). */
static struct { int at; uint32_t sum[3], cost; } g_ts2_map;

static void ts2_map_meter(void (*meter)(void))
{
    memset(&g_ts2_map, 0, sizeof g_ts2_map);
    meter();
}

static void ts2_map_cost(void (*cost)(void))
{
    uint32_t node = g_eax, n, scaled, share;

    for (n = 0; node && n < 1024 && ts2_vr_ok(node, 0x44); n++, node = TS2_MEM32(node + 0x40)) {
        uint32_t tile = TS2_MEM32(node + 0x2C);
        if (TS2_MEM32(node) == 1 && ts2_vr_ok(tile, 0x30))
            ts2_map_count(TS2_MEM32(tile + 0x2C) - 1, g_ts2_map.sum);
    }
    cost();
    scaled = (uint32_t)(((uint64_t)g_eax * TS2_MAP_OLD + TS2_MAP_NEW - 1) / TS2_MAP_NEW);
    share = ts2_map_share(g_ts2_map.sum);       /* of both lists, the second time */
    share = share > g_ts2_map.cost ? share - g_ts2_map.cost : 0;
    g_eax = scaled > share ? scaled : share;
    if (!g_ts2_map.at++)
        g_ts2_map.cost = g_eax;
}

/* A map read from a save (sub_0011F6B0(record, buffer): 0, or why not). One
 * whose tiles would run past the level's buffers is turned away as the game
 * turns away a damaged one; its file is left as it is. */
static void ts2_map_read(void (*read)(void))
{
    uint32_t buf = TS2_MEM32(g_esp + 8), sum[3];

    read();
    if (g_eax || !ts2_vr_ok(buf, 0x1FE0) || !ts2_map_saved((const uint8_t *)TS2_PTR8(buf), 0x1FE0, sum))
        return;
    if (ts2_map_share(sum) > TS2_MAP_OLD) {
        fprintf(stderr, "[TS2] MapMaker: a map not loaded: %u points of 2400, %u links of 4380, %u item "
                "spots of 1000\n", sum[0], sum[1], sum[2]);
        g_eax = 0xFFFFFFFDu;
    }
}

/* What a MapMaker map leaves of the level's memory (37 MB), once built. */
static void ts2_map_built(void (*build)(void))
{
    build();
    if (TS2_MEM32(0x4A46EC) == 0x64) {
        int32_t left = (int32_t)TS2_MEM32(0x3870E0);
        fprintf(stderr, "[TS2] MapMaker: level built, %.1f MB left, %u points, %u links, %u item spots%s\n",
                left / 1048576.0, TS2_MEM32(0x498360), TS2_MEM32(0x49835C), TS2_MEM32(0x4982C0),
                left < 6 * 1048576 ? ": LOW" : "");
    }
}
#endif
