/* The MapMaker randomizer on the disc's own data, and the kept runs.
 * Built and run by scripts/test_mapgen.py, which also builds it against an
 * older src/recomp_manual.c (OLD) to compare the maps the same seeds give. */
#include <assert.h>
#include MANUAL
#include <sys/stat.h>

ptrdiff_t g_xbox_mem_offset;
RECOMP_TLS struct recomp_cpu g_cpu;
int xbox_vr_files_list(const char *d, xbox_vr_file_fn f, void *c) { (void)d; (void)f; (void)c; return 0; }
void *xbox_vr_files_open(const char *p, const char *m) { return fopen(p, m); }
int xbox_vr_player_dir(const char *s, char *o, size_t n) { (void)s; (void)o; (void)n; return 0; }
int recomp_make_dirs(const char *p) { (void)p; return 1; }  /* the PC branch's */
int xbox_vr_saves_dir(char *o, size_t n) { (void)o; (void)n; return 0; }
static const char *game, *out;
static int trashed;

FILE *xbox_guest_fopen(const char *path, const char *mode)
{
    char p[600], *c;
    if (!strncmp(path, "\\Device\\CdRom0\\", 15))
        snprintf(p, sizeof p, "%s/%s", game, path + 15);
    else {
        const char *u = strstr(path, "4553000a\\");
        assert(u);
        snprintf(p, sizeof p, "%s/%.12s", out, u + 9);
        if (*mode == 'w')
            mkdir(p, 0777);
        snprintf(p, sizeof p, "%s/%s", out, u + 9);
    }
    for (c = p; *c; c++)
        if (*c == '\\')
            *c = '/';
    return fopen(p, mode);
}
void xbox_XcHMAC(const unsigned char *k, uint32_t kn, const unsigned char *a, uint32_t an, const unsigned char *b,
                 uint32_t bn, unsigned char *d)
{ (void)k; (void)kn; (void)a; (void)an; (void)b; (void)bn; memset(d, 7, 20); }
int xbox_vr_saves_trash(const char *folder)
{
    char a[600], b[640];
    assert(strlen(folder) == 12);
    snprintf(a, sizeof a, "%s/%s", out, folder);
    snprintf(b, sizeof b, "%s/deleted%d_%s", out, trashed++, folder);
    return rename(a, b) == 0;
}
int xbox_vr_menu_is_open(void) { return 0; }
int recomp_config_user_dir(char *o, size_t n) { snprintf(o, n, "%s", out); return 1; }
int recomp_config_bool(const char *e, const char *k, int f) { (void)e; (void)k; return f; }

static void job(uint32_t seed)
{
    int k;
    ts2_mg_options();
#ifndef OLD
    ts2_runs_pressed();
#endif
    g_mg_batch_n = g_mg_batch_at = 1;
    ts2_mj_start(seed);
    for (k = 0; k < 20000 && g_mj.stage != MJ_DONE && g_mj.stage != MJ_FAIL; k++) {
        g_mj.since = 0;
        ts2_mj_step();
    }
}

static uint32_t crc(uint32_t *size)
{
    static uint8_t b[0x4000];
    char folder[200], path[240];
    size_t n;
    FILE *f;
    ts2_mg_folder(g_mj.name, folder, sizeof folder);
    snprintf(path, sizeof path, "%s\\anicemap.mkr", folder);
    f = xbox_guest_fopen(path, "rb");
    assert(f);
    n = fread(b, 1, sizeof b, f);
    fclose(f);
    *size = (uint32_t)n;
#ifndef OLD
    {
        uint32_t sum[3];
        assert(ts2_map_saved(b, (uint32_t)n, sum) && ts2_map_share(sum) <= TS2_MAP_OLD);
    }
#endif
    return ts2_mg_crc32(b, (uint32_t)n);
}

#ifndef OLD
static uint32_t cost_was;
static void cost(void) { g_eax = cost_was; g_ecx = 1; }
static void nothing(void) {}
static int read_as;
static void reads(void) { g_eax = (uint32_t)read_as; }

/* The meter's two lists, as sub_00114FB0 gives them to sub_00114E80. */
static uint32_t meter(int type, int placed, uint32_t c0, int held, uint32_t c1)
{
    uint32_t at = 0x600000, first[2] = { 0, 0 }, total, i, l;
    int count[2] = { placed, held };
    for (l = 0; l < 2; l++)
        for (i = 0; i < (uint32_t)count[l]; i++, at += 0x80) {
            memset(TS2_PTR8(at), 0, 0x80);
            TS2_MEM32(at) = 1;
            TS2_MEM32(at + 0x2C) = at + 0x44;
            TS2_MEM32(at + 0x44 + 0x2C) = (uint32_t)type + 1;
            TS2_MEM32(at + 0x40) = first[l];
            first[l] = at;
        }
    ts2_map_meter(nothing);
    g_eax = first[0]; cost_was = c0; ts2_map_cost(cost); total = g_eax;
    g_eax = first[1]; cost_was = c1; ts2_map_cost(cost); total += g_eax;
    return total;
}

static void sizes(void)
{
    uint8_t *m = (uint8_t *)TS2_PTR8(0x700000);
    uint32_t n, k, len;
    /* cost alone: stopped past 5000 of the old measure */
    assert(meter(1, 10, 4900, 1, 100) <= 3500 && meter(1, 10, 4950, 1, 60) > 3500);
    /* item spots, points: stopped past the buffer, wherever the tile lies */
    assert(meter(13, 70, 2000, 1, 40) <= 3500 && meter(13, 71, 2000, 1, 40) > 3500);
    assert(meter(29, 25, 100, 0, 0) <= 3500 && meter(29, 24, 100, 2, 100) > 3500);
    /* a save with that many */
    for (n = 71; n <= 72; n++) {
        memset(m, 0, 0x1FE0);
        ts2_mg_put32(m, 0x01324626u); ts2_mg_put32(m + 4, 0x7C);
        ts2_mg_put32(m + 8, 0x01324627u); ts2_mg_put32(m + 12, 0x364);
        len = 16 + 0x364;
        ts2_mg_put32(m + len, 0x01324628u); ts2_mg_put32(m + len + 4, 20 * n + 24);
        for (k = 0, len += 8; k < n; k++) {
            ts2_mg_put32(m + len, 13);
            m[len + 10] = k == 3 ? 2 : 0;
            len += k == 3 ? 44 : 20;
        }
        g_esp = 0x710000;
        TS2_MEM32(g_esp + 8) = 0x700000;
        read_as = 0; ts2_map_read(reads);
        assert(g_eax == (n == 71 ? 0u : 0xFFFFFFFDu));
        read_as = -4; ts2_map_read(reads);
        assert(g_eax == 0xFFFFFFFCu);
    }
}

static void press(int *b) { ++*b; ts2_runs_poll(); }

static void runs(void)
{
    char path[600];
    float was;
    int i;
    snprintf(path, sizeof path, "%s/ts2_runs.conf", out);
    remove(path);
    memset(g_runs, 0, sizeof g_runs);
    g_runs_loaded = 0;
    ts2_runs_poll();
    /* 904,050 typed; a seventh digit is not taken; nothing typed sets nothing */
    press(&g_runs[0].key[11]);
    assert(g_rando_seed == 1.0f);
    press(&g_runs[0].key[8]); press(&g_runs[0].key[10]); press(&g_runs[0].key[3]);
    press(&g_runs[0].key[10]); press(&g_runs[0].key[4]); press(&g_runs[0].key[10]); press(&g_runs[0].key[0]);
    assert(!strcmp(g_runs[0].typed_text, "904050"));
    press(&g_runs[0].key[11]);
    assert(ts2_rando_seed() == 904050u && g_mg_seed == 1.0f);
    assert(ts2_runs_next(999999) == 1 && ts2_runs_next(41) == 42);
    /* a run under Each time and Random keeps its set, and is Fixed when used */
    g_rando_on = 1; g_rando_set = 2; g_rando_tough = 3; g_rando_seed_type = 1; g_rando_preset = 3;
    ts2_runs_story(20, 123456, 5);
    ts2_runs_story(20, 123456, 5);
    assert(g_runs[0].n == 1);
    g_rando_set = 0; g_rando_tough = 0;
    press(&g_runs[0].use);
    assert(g_rando_set == 8 && g_rando_tough == 3 && ts2_rando_seed() == 123456 && !g_rando_preset);
    ts2_rando_poll();
    assert(g_rando_set == 8);
    for (i = 0; i < 12; i++)
        ts2_runs_story(32, 1000u + (uint32_t)i, -1);
    assert(g_runs[0].n == RUNS_KEEP && g_runs[0].run[0].seed == 1011 && g_runs[0].run[7].seed == 1004);
    g_runs[0].moves = -1; ts2_runs_poll();
    assert(g_runs[0].at == 7);
    /* the page's own rows, then another start of the app */
    g_mg_bright = 130; g_mg_guns = 7; g_mg_seed_type = 0; was = g_mg_bright;
    press(&g_runs[1].key[6]); press(&g_runs[1].key[11]);
    assert(g_mg_seed == 7.0f && ts2_runs_write(path));
    memset(g_runs, 0, sizeof g_runs);
    g_runs_loaded = 0;
    g_mg_bright = 100; g_mg_seed = 1; g_mg_guns = 0; g_rando_seed = 1; g_rando_set = 1;
    ts2_runs_poll();
    assert(g_mg_bright == was && g_mg_seed == 7 && g_mg_guns == 7 && g_mg_seed_type == 0);
    assert(g_rando_seed == 123456 && g_rando_set == 8 && g_runs[0].n == RUNS_KEEP);
    assert(!strcmp(g_runs[0].run[0].name, "Wild West"));
    /* a damaged file is passed over */
    { FILE *f = fopen(path, "w"); fputs("0 r 11 5 1 2\n1 n 99 5\nrubbish\n0 r 11 9 1 1 1 1 1 1 1 1 1 1 nan x\n", f); fclose(f); }
    memset(g_runs, 0, sizeof g_runs);
    g_runs_loaded = 0;
    ts2_runs_poll();
    assert(!g_runs[0].n && !g_runs[1].n && !g_runs[0].own);
    remove(path);
}

/* The same map again changes nothing; a map changed since is set aside. */
static void kept(void)
{
    char folder[200], path[240];
    uint32_t size;
    FILE *f;
    int before;
    g_mg_theme = g_mg_style = g_mg_floors = g_mg_mirror = g_mg_story = g_mg_best = 0; g_mg_size = 0;
    job(424242); assert(g_mj.stage == MJ_DONE);
    before = trashed;
    job(424242); assert(g_mj.stage == MJ_DONE && trashed == before);
    ts2_mg_folder(g_mj.name, folder, sizeof folder);
    snprintf(path, sizeof path, "%s\\anicemap.mkr", folder);
    f = xbox_guest_fopen(path, "ab"); fputc(1, f); fclose(f);
    job(424242); assert(g_mj.stage == MJ_DONE && trashed == before + 1);
    crc(&size);
    assert(g_runs[1].n >= 1 && g_runs[1].run[0].seed == 424242 && !strcmp(g_runs[1].run[0].name, g_mj.name));
}
#endif

int main(int argc, char **argv)
{
    static uint8_t *ram;
    int from, to, seed, size, best;
    FILE *f;
    assert(argc == 8);
    game = argv[1]; out = argv[3];
    from = atoi(argv[4]); to = atoi(argv[5]); size = atoi(argv[6]); best = atoi(argv[7]);
    ram = calloc(1, 0x4000000);
    f = fopen(argv[2], "rb");
    assert(ram && f && fread(ram, 1, 0x4000000, f) > 0x400000);
    fclose(f);
    g_xbox_mem_offset = (ptrdiff_t)ram;
    if (!freopen("/dev/null", "w", stderr))
        return 1;
#ifndef OLD
    if (!from) {
        sizes();
        runs();
        kept();
        puts("sizes, typed seeds, kept runs and set-aside maps passed");
        return 0;
    }
    g_mg_best = (float)best;
#endif
    for (seed = from; seed < to; seed++) {
        uint32_t n = 0, c = 0;
        float score = 0;
        g_mg_size = (float)size;
        g_mg_theme = (float)(seed % 6);
        g_mg_style = (float)(seed % 5);
        g_mg_floors = (float)(seed / 5 % 4);
        g_mg_mirror = (float)(seed % 7 == 3);
        g_mg_fair = (float)(seed % 3 == 1);
        g_mg_story = seed % 7 == 3 ? 0.0f : seed % 11 == 5 ? 1.0f : 0.0f;
        g_mg_big_hall = (float)(seed % 13 == 2);
        job((uint32_t)seed);
        if (g_mj.stage == MJ_DONE)
            c = crc(&n);
#ifndef OLD
        if (g_mj.stage == MJ_DONE)
            score = ts2_mg_score(g_mj.item_type, g_mj.item_tile, g_mj.nitems, g_mj.target);
        assert(!best || !(g_mj.best_score > 0) || fabsf(score - g_mj.best_score) < 0.01f);
#endif
        printf("%d %d %d %u %08x %u %u %.2f\n", seed, g_mj.stage == MJ_DONE, g_mj.n, n, c,
               g_ml.sum[3] + g_ml.reserve, g_ml.sum[0], (double)score);
    }
    return 0;
}
