/* Built by test_arenas.py with functions from this build's own lift. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#define RECOMP_GENERATED_CODE
#define RECOMP_NO_SIMD
#include "recomp_funcs.h"
#undef RECOMP_ITAIL
#define RECOMP_ITAIL(x) abort()
#undef RECOMP_BACKEDGE
#define RECOMP_BACKEDGE() ((void)0)

RECOMP_TLS struct recomp_cpu g_cpu;
ptrdiff_t g_xbox_mem_offset;
static unsigned char ram[0x800000];
#define TS2_MEM32(a) MEM32(a)
#define TS2_PTR8(a) ((char *)&ram[a])

static uint32_t next_va = 0x700000, rows, selected, pad_data, pad_size;
static const char *preview, *story, *chicago, *tokyo, *match;
static int ts2_vr_ok(uint32_t a, uint32_t n) { return a && a < sizeof ram && n <= sizeof ram - a; }
static uint32_t xbox_HeapAlloc(uint32_t n, uint32_t align)
{
    uint32_t va = (next_va + align - 1) & ~(align - 1);
    assert(ts2_vr_ok(va, n));
    next_va = va + n;
    return va;
}
static uint32_t ts2_guest_string(const char *s)
{
    uint32_t va = xbox_HeapAlloc(strlen(s) + 1, 4);
    strcpy(TS2_PTR8(va), s);
    return va;
}
static FILE *xbox_guest_fopen(const char *s, const char *mode)
{
    const char *file = strstr(s, "l_34_ST") ? story : strstr(s, "l_20_ST") ? chicago :
                       strstr(s, "l_38_ST") ? tokyo : strstr(s, "l_100") ? match : preview;
    assert(!strcmp(s, "\\Device\\CdRom0\\data\\arcade\\l_105.pak") ||
           !strcmp(s, "\\Device\\CdRom0\\data\\arcade\\l_100.pak") ||
           !strcmp(s, "\\Device\\CdRom0\\data\\story\\l_20_ST.pak") ||
           !strcmp(s, "\\Device\\CdRom0\\data\\story\\l_38_ST.pak") ||
           !strcmp(s, "\\Device\\CdRom0\\data\\story\\l_34_ST.pak"));
    return file ? fopen(file, mode) : NULL;
}
static void mount_preview(void)
{
    uint32_t h[5], dir, names, rec = 0x3585F8 + 32 * MEM32(0x3585D8);
    const char *path = TS2_PTR8(MEM32(g_esp + 4));
    const char *file = !strcmp(path, "host0:data/story/l_34_ST.pak") ? story :
                       !strcmp(path, "host0:data/story/l_20_ST.pak") ? chicago :
                       !strcmp(path, "host0:data/story/l_38_ST.pak") ? tokyo :
                       !strcmp(path, "host0:data/arcade/l_100.pak") ? match : preview;
    FILE *f = fopen(file, "rb");
    assert(file != preview || !strcmp(path, "host0:data/arcade/l_105.pak"));
    assert(f && fread(h, 4, 5, f) == 5 && h[2] < 20000);
    dir = xbox_HeapAlloc(h[2] * 12, 4);
    names = xbox_HeapAlloc(h[4], 4);
    assert(!fseek(f, h[1], SEEK_SET) && fread(&ram[dir], 12, h[2], f) == h[2]);
    assert(!fseek(f, h[3], SEEK_SET) && fread(&ram[names], 1, h[4], f) == h[4]);
    fclose(f);
    for (uint32_t i = 0; i < h[2]; i++)
        MEM32(dir + 12 * i) += names;
    MEM32(rec + 12) = h[2];
    MEM32(rec + 24) = dir;
    MEM32(0x3585D8)++;
    g_esp += 4;
}
static const struct { uint32_t level; void (*mount)(void); } k_ts2_rando = {0x4A46EC, mount_preview};

#include "../src/ts2_arenas.h"
#include "lift.inc"

#define STUB(fn, value) void fn(void) { g_eax = (value); g_esp += 4; }
STUB(sub_000ED390, 0x520000)
STUB(sub_000F0580, 240)
STUB(sub_000F0EC0, 0x530000 + 256 * rows++)
STUB(sub_000ED7D0, selected)
STUB(sub_00088010, 0)
STUB(sub_001AE970, 0)
STUB(sub_001D29C7, 0)
STUB(sub_000F1160, 0)
STUB(sub_000F02C0, 0)
STUB(sub_000EDD50, 0)
STUB(sub_000ED750, 0)
STUB(sub_000EDEC0, 0)
STUB(sub_000EFA60, 0)
STUB(sub_000874C0, 0)

/* The pad file as already loaded: its record's +0x10 data, +0x14 size. */
void sub_001494C0(void)
{
    MEM32(0x540010) = pad_data;
    MEM32(0x540014) = pad_size;
    g_eax = 0x540000;
    g_esp += 4;
}
STUB(sub_00086970, 0)
STUB(sub_0012E150, UINT32_MAX)
STUB(sub_00195AE0, 0x540100)    /* the profile's record: no weapon set chosen */
STUB(sub_0003CED0, 0)
STUB(sub_0003CEE0, 0)
STUB(sub_0008C300, 0)
STUB(sub_000A6A30, 0)
STUB(sub_0011F300, 0)
STUB(sub_0003DB50, 0)
STUB(sub_0003DB60, 0)

static uint32_t invoke(void (*fn)(void), uint32_t arg)
{
    g_esp = 0x600000;
    MEM32(g_esp + 4) = arg;
    fn();
    assert(g_esp == 0x600004);
    return g_eax;
}

static void check_arena(uint32_t n, uint32_t row_va, const char *label)
{
    static const uint32_t story[ARENAS] = { 0x2F8E70, 0x3355A8, 0x3069E8, 0x331948, 0x3024C8 };
    const Ts2Arena *a = &k_arenas[n];
    selected = row_va;
    assert(ARENA_ROWS + 0x30 * MEM32(selected + 24) == ts2_arena_row(a) && !(MEM32(selected + 40) & 1));
    assert(!a->row || MEM32(selected + 24) == a->row);
    assert(MEM32(ts2_arena_layout[n]) == 0x67);
    for (uint32_t i = 28; i < 0x5C; i += 4)     /* the fields the game's own rows have */
        assert(i == 32 || MEM32(selected + i) == MEM32(0x530000 + i));
    assert(!strcmp(TS2_PTR8(MEM32(selected + 32)), label));
    assert(MEM32(selected + 48) == 0x941F0);
    invoke(sub_000941F0, 0x510000);
    assert(MEM32(0x35C418) == MEM32(selected + 24) && MEM32(0x35C41C) == a->level);
    MEM32(0x4AD80C) = 3;
    assert(invoke(sub_000DEAE0, a->level) == ts2_arena_layout[n] && ts2_arena_layout[n]);
    MEM32(0x4AD80C) = 4;
    assert(invoke(sub_000DEAE0, a->level) == story[n]);
    MEM32(0x4AD80C) = 3;
}

static void check_list(uint32_t frontend, uint32_t rule, int network, int extra)
{
    unsigned char stock[32 * 256];
    uint32_t count, n, label[ARENAS], before[ARENAS];
    for (n = 0; n < ARENAS; ++n) {
        label[n] = MEM32(0x335EA8) + k_arenas[n].name * 4;
        before[n] = MEM32(label[n]);
    }
    MEM32(0x35C40C) = frontend;
    MEM32(0x35C42C) = rule;
    MEM32(0x39A798) = network;
    rows = 0;
    memset(&ram[0x530000], 0, sizeof stock);
    invoke(sub_00094360_gen, 0x510000);
    count = rows;
    assert((count || !extra) && count + ARENAS <= 32);
    memcpy(stock, &ram[0x530000], sizeof stock);
    rows = 0;
    memset(&ram[0x530000], 0, sizeof stock);
    invoke(sub_00094360, 0x510000);
    assert(rows == count + (extra ? ARENAS : 0) && !memcmp(stock, &ram[0x530000], count * 256));
    for (n = 0; n < ARENAS; ++n)
        assert(MEM32(label[n]) == before[n] && !MEM32(ts2_arena_row(&k_arenas[n]) + 0x1C));
    if (!extra) {
        for (n = 0; n < ARENAS; ++n)
            assert(invoke(sub_000DEA80, k_arenas[n].level) == k_arenas[n].arcade);
        return;
    }
    check_arena(0, 0x530000 + count++ * 256, "Siberia Dam");
    check_arena(2, 0x530000 + (count + 0) * 256, "Notre Dame");
    check_arena(3, 0x530000 + (count + 1) * 256, "Chicago");
    check_arena(4, 0x530000 + (count + 2) * 256, "NeoTokyo");
    check_arena(1, 0x530000 + (count + 3) * 256, "Wild West");
}

static void check_pictures(uint32_t expected)
{
    for (uint32_t n = 0; n < ARENAS; ++n)
        assert(MEM32(ts2_arena_row(&k_arenas[n]) + 8) == (expected ? k_arenas[n].texture : UINT32_MAX));
}

/* Load a level's own pad file with the lifted loader, stock and wrapped. */
static void check_pads(uint32_t n, const char *file, uint32_t keep, uint32_t spot_keep)
{
    static unsigned char pads[1024 * 32], links[2048 * 20];
    const Ts2Arena *a = &k_arenas[n];
    uint32_t data = 0x640000, count, link_count, spots, kept = 0, i, gate;
    FILE *f = fopen(file, "rb");
    assert(f && (pad_size = (uint32_t)fread(&ram[data], 1, 0x10000, f)) > 12);
    fclose(f);
    pad_data = data;
    MEM32(0x3A2F28) = 0x660000;
    MEM32(0x3A2F2C) = 0x668000;
    MEM32(0x3A2F30) = 0x673000;
    MEM32(k_ts2_rando.level) = a->level;
    MEM32(0x35C40C) = 5; MEM32(0x35C42C) = 3; MEM32(0x39A798) = 0;

    MEM32(0x4AD80C) = 4;                    /* Story keeps every pad */
    invoke(sub_0012FF30, 0);
    count = MEM32(0x498360); link_count = MEM32(0x49835C); spots = MEM32(0x4982C0);
    assert(count == MEM32(data + 4) && count <= 1024);
    assert(link_count == MEM32(data + 8) && link_count <= 2048);
    memcpy(pads, &ram[0x660000], count * 32);
    memcpy(links, &ram[0x668000], link_count * 20);
    MEM32(0x4AD80C) = 3; MEM32(0x35C40C) = 6; /* as does any other Arcade menu */
    invoke(sub_0012FF30, 0);
    assert(MEM32(0x498360) == count && !memcmp(pads, &ram[0x660000], count * 32));
    assert(MEM32(0x49835C) == link_count && !memcmp(links, &ram[0x668000], link_count * 20));
    assert(MEM32(0x4982C0) == spots);

    MEM32(0x35C40C) = 5;
    invoke(sub_0012FF30, 0);
    for (i = 0; i < count; ++i) {
        uint32_t id, room;
        float z;
        memcpy(&id, pads + 32 * i, 4);
        memcpy(&room, pads + 32 * i + 8, 4);
        memcpy(&z, pads + 32 * i + 20, 4);
        room &= 0xFFFF;
        if (room < 64 && (a->rooms >> room & 1) && (n != 3 || room != 19 || z > -103) &&
            (n != 4 || ((room != 9 || z > 37.5f) && (room != 15 || z > -55)))) {
            assert(invoke(sub_0012FE70, id) == kept);
            assert(!memcmp(&ram[0x660000 + 32 * kept++], pads + 32 * i, 32));
        } else
            assert(invoke(sub_0012FE70, id) == UINT32_MAX);
    }
    assert(kept == keep && MEM32(0x498360) == kept);
    assert(MEM32(0x3A2ED4) + MEM32(0x39B164) == MEM32(0x49835C) && MEM32(0x3A2ECC) == kept);
    for (i = 0; i < MEM32(0x49835C); ++i)
        assert(MEM32(0x668000 + 20 * i + 4) < kept && MEM32(0x668000 + 20 * i + 8) < kept);
    assert(MEM32(0x4982C0) == spot_keep && MEM32(0x3A2F20) == spot_keep);
    for (i = 0; i < spot_keep; ++i)
        assert(invoke(sub_0012FE70, MEM32(0x673000 + 32 * i + 8) & 0xFFFF) < kept);
    fprintf(stderr, "level %u: %u of %u pads, %u of %u links, %u of %u firing spots kept\n",
            a->level, kept, count, MEM32(0x49835C), link_count, spot_keep, spots);

    /* The doors appear in either rule, locked, each on a pad that is there. */
    gate = MEM32(ts2_arena_layout[n] + 0x1C);
    assert(MEM32(ts2_arena_layout[n] + 0x20) == (n == 4 ? 7u : 2u));
    for (i = 0; i < (n == 4 ? 7u : 2u); ++i, gate += 0x58) {
        assert(MEM32(gate) == i && MEM32(gate + 8) == (n == 1 ? 0x309 : n == 2 ? 0x362 : n == 3 ? 0x343 : 0x292));
        assert(MEM32(gate + 0xC) < 0x10);   /* a type sub_000E0750 places by position */
        assert(MEM32(gate + 0x10) == UINT32_MAX && !MEM32(gate + 0x20) && (MEM32(gate + 0x24) & 1) &&
               MEM32(gate + 0x30) == UINT32_MAX && MEM32(gate + 0x34) == UINT32_MAX);
        assert(n != 4 || (MEM32(gate + 0x24) == 0x1001 && !MEM32(gate + 0x40) && !MEM32(gate + 0x44)));
        assert(invoke(sub_0012FE70, MEM32(gate + 0x14)) < kept);
        MEM32(0x4AD818) = 0;
        MEM32(0x4AD810) = 2;
        for (MEM32(0x4AD80C) = 0; MEM32(0x4AD80C) < 12; ++MEM32(0x4AD80C))
            assert(!!invoke(sub_000DF210, MEM32(gate + 4)) == !!invoke(sub_000DF210, 0x67));
        MEM32(0x4AD80C) = 3;
    }
}

/* Notre Dame's door model comes from the Story pack, and only that file,
 * only in the arena; without the pack the arena has no doors. */
static void check_door_pack(const char *pack)
{
    uint32_t *mounts = (uint32_t *)&ram[0x3585D8], rec = 0x3585F8 + 32, count;
    MEM32(0x35C40C) = 5; MEM32(0x35C42C) = 4; MEM32(0x39A798) = 0;
    MEM32(0x4AD80C) = 3;
    count = ts2_arena_layout[2] + 0x20;
    *mounts = 1; MEM32(k_ts2_rando.level) = 34; story = NULL;
    ts2_arena_doors();
    assert(*mounts == 1 && MEM32(count) == 0);
    story = pack;
    MEM32(k_ts2_rando.level) = 32; ts2_arena_doors(); assert(*mounts == 1);
    MEM32(k_ts2_rando.level) = 34;
    MEM32(0x4AD80C) = 4; ts2_arena_doors(); assert(*mounts == 1);
    MEM32(0x4AD80C) = 3;
    MEM32(0x35C40C) = 6; ts2_arena_doors(); assert(*mounts == 1);
    MEM32(0x35C40C) = 5; ts2_arena_doors();
    assert(*mounts == 2 && MEM32(count) == 2 && MEM32(rec + 12) == 1);
    assert(!strcmp(TS2_PTR8(MEM32(MEM32(rec + 24))), "ob/notredame/ndamedoor2.xbr"));
    printf("door %u %u\n", MEM32(MEM32(rec + 24) + 4), MEM32(MEM32(rec + 24) + 8));
    *mounts = 1;
}

/* Chicago opens its Story pack whole and the match's five pictures, only in
 * the arena; and then the packs a match has hold every name it can ask for. */
static void check_level_pack(void)
{
    uint32_t *mounts = (uint32_t *)&ram[0x3585D8], rec = 0x3585F8 + 32;
    MEM32(0x35C40C) = 5; MEM32(0x35C42C) = 3; MEM32(0x39A798) = 0; MEM32(0x4AD80C) = 3;
    *mounts = 1;
    MEM32(k_ts2_rando.level) = 32; ts2_arena_pack(); assert(*mounts == 1);
    MEM32(k_ts2_rando.level) = 20;
    MEM32(0x4AD80C) = 4; ts2_arena_pack(); assert(*mounts == 1);
    MEM32(0x4AD80C) = 3;
    MEM32(0x35C40C) = 6; ts2_arena_pack(); assert(*mounts == 1);
    MEM32(0x35C40C) = 5; ts2_arena_pack();
    assert(*mounts == 3 && MEM32(rec + 12) > 1000 && MEM32(rec + 32 + 12) == 5);
    ts2_arena_doors(); assert(*mounts == 3);
    *mounts = 1; MEM32(k_ts2_rando.level) = 38; ts2_arena_pack();
    assert(*mounts == 3 && MEM32(rec + 12) == 971 && MEM32(rec + 32 + 12) == 5);
    *mounts = 1;
}

/* The scenery: the chosen pieces in a match, the rest as it was, and one more
 * blocked door. The game's own table is not touched. */
static void check_props(void)
{
    const Ts2Arena *a = &k_arenas[3];
    uint32_t stock = MEM32(a->arcade + 0xC), count = MEM32(a->arcade + 0x10), i, j;
    uint32_t table = MEM32(ts2_arena_layout[3] + 0xC), last = table + 0x34 * count;
    assert(count == 176 && MEM32(ts2_arena_layout[3] + 0x10) == count + 1 && table != stock);
    MEM32(0x4AD818) = 0; MEM32(0x4AD80C) = 3;
    for (i = 0; i < count; ++i) {
        int chosen = 0;
        for (j = 0; j < a->prop_count; ++j)
            chosen |= a->props[j] == i;
        assert(!memcmp(&ram[table + 0x34 * i + 8], &ram[stock + 0x34 * i + 8], 0x34 - 8));
        for (j = 1; j <= 8; ++j) {
            int all = j != 4 && j != 5;  /* 6, a preview, uses Deathmatch's bit */
            MEM32(0x4AD80C) = j;
            assert(!!invoke(sub_000DF210, MEM32(table + 0x34 * i + 4)) ==
                   ((chosen && all) || invoke(sub_000DF210, MEM32(stock + 0x34 * i + 4))));
        }
        MEM32(0x4AD80C) = 3;
        assert(!invoke(sub_000DF210, MEM32(stock + 0x34 * i + 4)) || i == 148 || i == 149 ||
               MEM32(stock + 0x34 * i + 4) == 0x1810BFF);
    }
    assert(MEM32(last + 8) == 0x346 && MEM32(table + 0x34 * 108 + 8) == 0x346);
    assert(invoke(sub_000DF210, MEM32(last + 4)));
    for (i = 0; i < 2; ++i) {
        uint32_t p = i ? last : table + 0x34 * 108;
        printf("block %f %f %f %f\n", MEMF(p + 0xC), MEMF(p + 0x10), MEMF(p + 0x14), MEMF(p + 0x1C));
    }
}

/* NeoTokyo's comes from the Story table: what every rule shows, and four more. */
static void check_neo_props(void)
{
    uint32_t table = MEM32(ts2_arena_layout[4] + 0xC), stock = 0x2FE480, i;
    assert(MEM32(0x3024C8 + 0xC) == stock && MEM32(0x3024C8 + 0x10) == 38);
    assert(MEM32(ts2_arena_layout[4] + 0x10) == 38 && table != stock);
    MEM32(0x4AD818) = 0; MEM32(0x4AD80C) = 3;
    for (i = 0; i < 38; ++i) {
        assert(!memcmp(&ram[table + 0x34 * i + 8], &ram[stock + 0x34 * i + 8], 0x34 - 8));
        assert(!!invoke(sub_000DF210, MEM32(table + 0x34 * i + 4)) ==
               (i <= 16 || i == 22 || i == 23 || (i >= 24 && i <= 27)));
    }
}

/* The default weapons, as the game's own lookup finds them for the match:
 * the Story level's, with its tools and spare slots replaced at most once. */
static void check_weapons(uint32_t n)
{
    static const uint32_t stand_in[ARENAS] = { 0, 27, 37, 0, 31 };
    const Ts2Arena *a = &k_arenas[n];
    uint32_t set, story_set = ARENA_SETS + ARENA_SET_SIZE * a->story_set, i, j, own;
    assert(MEM32(MEM32(a->entry - 4) + 4) == a->story_set);
    MEM32(k_ts2_rando.level) = MEM32(0x35C41C) = a->level;
    MEM32(0x4AD80C) = 3; MEM32(0x4AD818) = 0; MEM32(0x35F0E4) = 0;
    MEM32(0x35C40C) = 5; MEM32(0x35C42C) = 3; MEM32(0x39A798) = 0;
    set = invoke(sub_000DFC10, 0);
    MEM32(0x35C41C) = a->level;
    assert(invoke(sub_0008C1C0, 0) == set);     /* the menu shows the same ones */
    assert(MEM32(set) == 0 && MEM32(set + 4) == 5);
    for (i = 0; i < 5; ++i) {
        for (own = j = 0; j < MEM32(story_set + 4); ++j)
            own |= MEM32(story_set + 8 + 4 * j) == MEM32(set + 8 + 4 * i);
        assert(MEM32(set + 8 + 4 * i) == a->guns[i] && (own || a->guns[i] == stand_in[n]));
        for (j = 0; j < i; ++j)
            assert(a->guns[i] != a->guns[j]);
    }
    for (; i < 15; ++i)
        assert(!MEM32(set + 8 + 4 * i));
    MEM32(0x4AD80C) = 4;                        /* Story keeps its own */
    assert(invoke(sub_000DFC10, 0) == story_set);
    MEM32(0x4AD80C) = 3;
}

/* What each mode is given, by the game's own filter: the mode ids are 1
 * BagTag, 2 Capture the Bag, 3 Deathmatch and its family, 7 Flame Tag and
 * Virus, 8 Zones. */
static void print_layout(uint32_t n)
{
    static const uint32_t ids[] = { 3, 1, 2, 7, 8 };
    uint32_t va = ts2_arena_layout[n], i, k;
    MEM32(0x4AD818) = 0;
    for (k = 0; k < 5; ++k) {
        uint32_t id = ids[k], slots = 0, starts = 0, team[2] = { 0, 0 };
        uint32_t bags = 0, bases = 0, zones = 0, speeds = 0;
        MEM32(0x4AD80C) = id;
        printf("%u:%u", k_arenas[n].level, id);
        for (i = 0; i < MEM32(va + 40); ++i) {
            uint32_t s = MEM32(va + 36) + 20*i;
            if (!invoke(sub_000DF210, MEM32(s)))
                continue;
            assert((MEM32(s + 8) & 3) == 3);
            starts++;
            team[0] += MEM32(s + 8) >> 2 & 1;
            team[1] += MEM32(s + 8) >> 3 & 1;
            printf(" %u", MEM32(s + 4));
        }
        for (i = 0; i < MEM32(va + 24); ++i) {
            uint32_t p = MEM32(va + 20) + 32*i, type = MEM32(p + 4), slot = MEM32(p + 8);
            if (!invoke(sub_000DF210, MEM32(p)))
                continue;
            if (type == 2)
                slots |= 1u << slot;
            bags += type == 1 && MEM32(p + 12) == 5 && MEM32(p + 16) == (uint32_t)-2;
            zones += type == 32 && slot == 2 && !MEM32(p + 12);
            speeds += type == 128 && slot == 1;
            if (type == 32 && slot < 2) {
                assert(MEM32(p + 12) == slot + 1);
                bases |= 1u << slot;
            }
            printf(" %u", MEM32(p + 24));
        }
        assert(slots == 31 && bags == (id == 1) && bases == (id == 2 ? 3u : 0u));
        assert(id == 8 ? zones >= 4 && zones <= 5 : !zones);
        assert(speeds == (id == 7 ? 4u : 0u));
        assert(id == 2 ? starts == 12 && team[0] == 6 && team[1] == 6 : starts >= 16 && !team[0] && !team[1]);
        printf("\n");
    }
    MEM32(0x4AD80C) = 3;
    {
        const Ts2ArenaModes *m = k_arenas[n].modes;
        printf("bases%u %u %u", k_arenas[n].level, m->base[0], m->base[1]);
        for (i = 0; i < 12; ++i)
            printf(" %u", m->team[i / 6][i % 6]);
        printf("\n");
    }
}

/* Use a real profile slot with zero medal and challenge bits. Check a
 * stock starter and two reward requirements so an unlock-all override
 * cannot accidentally turn this into a passing first-run test. */
static void fresh_profile(uint32_t slot)
{
    uint32_t profile = 0x560000 + slot * 0x20D8;
    memset(&ram[profile], 0, 0x20D8);
    MEM32(0x493144) = 0x560000;
    MEM32(0x3F4E90) = slot;
    MEM32(0x3F4E8C) = profile;
    MEM32(0x35F228) = MEM32(0x35F22C) = 0;
    assert(invoke(sub_001AEA70, 0) == 1);
    assert(invoke(sub_001AEA70, 6) == 0);
    assert(invoke(sub_001AEA70, 13) == 0);
}

int main(int argc, char **argv)
{
    FILE *f = fopen("guest.bin", "rb");
    uint32_t n;
    assert(argc == 10 && f && fread(ram, 1, sizeof ram, f) == sizeof ram);
    fclose(f);
    g_xbox_mem_offset = (ptrdiff_t)ram;
    MEM32(0x3864FC) = 0;
    MEM32(0x4A46EC) = 101;
    MEM32(0x3585D8) = 1;
    g_esp = 0x600000;
    fresh_profile(0);
    chicago = argv[5];
    tokyo = argv[8];
    ts2_arena_preview();
    check_list(5, 3, 0, 1);
    check_list(5, 4, 0, 1);
    check_pictures(0);
    ts2_arena_layout[3] = 0; chicago = NULL;    /* not listed without its pack */
    assert(!ts2_arena_prepare(3));
    fresh_profile(15);
    preview = argv[1];
    chicago = argv[5];
    match = argv[6];
    ts2_arena_preview();
    assert(MEM32(0x3585D8) == 2 && MEM32(0x3585F8 + 32 + 12) == ARENAS);
    for (n = 0; n < ARENAS; ++n) {
        uint32_t entry = MEM32(0x3585F8 + 32 + 24) + 12 * n;
        assert(strstr(TS2_PTR8(MEM32(entry)), "/lvim_"));   /* in the pack's own order */
        assert(!n || strcmp(TS2_PTR8(MEM32(entry - 12)), TS2_PTR8(MEM32(entry))) < 0);
        MEM32(ts2_arena_texture(&k_arenas[n]) + 8) = UINT32_MAX;
    }
    check_list(5, 3, 0, 1);
    check_pictures(0);
    for (n = 0; n < ARENAS; ++n)
        MEM32(ts2_arena_texture(&k_arenas[n]) + 8) = 42;
    check_list(5, 4, 0, 1);
    check_pictures(1);
    for (n = 5; n <= 17; ++n)
        check_list(5, n, 0, n != 16);   /* every mode but Assault */
    check_list(5, 2, 0, 0);
    check_list(5, 5, 1, 0);
    check_list(6, 5, 0, 0);
    check_list(6, 3, 0, 0);
    check_list(5, 3, 1, 0);
    check_list(11, 4, 0, 0);
    MEM32(0x4A46EC) = 35;
    ts2_arena_preview();
    check_pictures(0);
    for (n = 0; n < ARENAS; ++n) {
        assert(MEM32(ts2_arena_texture(&k_arenas[n])) == (n == 2 || n == 3 ? 0x4000 : 0xC000));
        assert(MEM32(k_arenas[n].entry) == k_arenas[n].arcade);
    }
    assert(MEM32(k_arenas[0].arcade + 0x28) == 5 && MEM32(k_arenas[1].arcade + 0x28) == 7);
    check_door_pack(argv[4]);
    check_pads(1, argv[2], 112, 13);
    check_pads(2, argv[3], 131, 4);
    check_level_pack();
    check_props();
    check_neo_props();
    check_pads(3, argv[7], 180, 21);
    check_pads(4, argv[9], 209, 41);
    for (n = 0; n < ARENAS; ++n) {
        check_weapons(n);
        print_layout(n);
    }
    for (n = 0; n < ARENAS; ++n)
        for (uint32_t i = 0; i < k_arenas[n].gate_count; ++i) {
            const Ts2ArenaGate *g = &k_arenas[n].gates[i];
            printf("gate%u %f %f %f %f\n", k_arenas[n].level, g->x, g->y, g->z, g->yaw);
        }
    return 0;
}
