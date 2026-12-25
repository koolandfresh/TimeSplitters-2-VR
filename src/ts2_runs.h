/* Seeds typed in, the last runs kept, and the best of several layouts, for
 * the Story randomizer (page 1) and the MapMaker randomizer (page 2).
 * Included by recomp_manual.c after both features' rows.
 *
 * A run is a seed with every row that changes what it gives. The last eight
 * of each are kept in ts2_runs.conf beside vr_menu.conf, with the rows as
 * they are now once a button here has set them: the menu keeps only what is
 * changed with its own rows. */
#ifndef TS2_RUNS_H
#define TS2_RUNS_H

#define RUNS_KEEP 8
#define RUNS_ROWS 40
#define RUNS_SEED_MOST 999999u

extern int recomp_config_user_dir(char *out, size_t n);

typedef struct { uint32_t seed; float v[RUNS_ROWS]; char name[32]; } Ts2Run;

static float *const k_runs_story[] = {
    &g_rando_set, &g_rando_weapons, &g_rando_spots, &g_rando_supplies, &g_rando_enemies, &g_rando_guns,
    &g_rando_numbers, &g_rando_tough, &g_rando_twist, &g_rando_music, &g_rando_on
};
static float *const k_runs_map[] = {
    &g_mg_theme, &g_mg_style, &g_mg_floors, &g_mg_size, &g_mg_mirror, &g_mg_fair, &g_mg_story, &g_mg_loops,
    &g_mg_dead_ends, &g_mg_twist, &g_mg_branch, &g_mg_braid, &g_mg_spread, &g_mg_climbing, &g_mg_big_hall,
    &g_mg_lighting, &g_mg_floor_light, &g_mg_light_zones, &g_mg_light_fx, &g_mg_fx_kind, &g_mg_fx_speed,
    &g_mg_bright, &g_mg_corridor_light, &g_mg_guns, &g_mg_gun_items, &g_mg_ammo, &g_mg_health, &g_mg_armour,
    &g_mg_powerups, &g_mg_place, &g_mg_starts, &g_mg_team_starts, &g_mg_bases, &g_mg_bag, &g_mg_teleports,
    &g_mg_zones, &g_mg_music, &g_mg_name_kind, &g_mg_best
};

typedef struct {
    float *const *rows;
    int n;
    float *seed, *type, *preset[2];
    float fixed;                        /* SEED TYPE's Fixed: the two pages' rows differ */
} Ts2RunKind;
static const Ts2RunKind k_runs[2] = {
    { k_runs_story, sizeof k_runs_story / sizeof k_runs_story[0], &g_rando_seed, &g_rando_seed_type,
      { &g_rando_preset, NULL }, 0.0f },
    { k_runs_map, sizeof k_runs_map / sizeof k_runs_map[0], &g_mg_seed, &g_mg_seed_type,
      { &g_mg_made_for, &g_mg_players }, 1.0f }
};

static struct {
    Ts2Run run[RUNS_KEEP];
    int n, at;                          /* how many; the one shown */
    int own;                            /* the rows are kept here too */
    int key[12], key_done[12], moves, use, use_done, again, again_done;
    uint32_t typed;
    char typed_text[24], pick_text[24], seed_text[24], said[24], again_said[24];
} g_runs[2];
static int g_runs_loaded;
static uint32_t g_runs_kept;            /* what the file holds, to see a change */
static time_t g_runs_due;

static void ts2_runs_now(int kind, Ts2Run *r)
{
    const Ts2RunKind *k = &k_runs[kind];
    int i;
    memset(r, 0, sizeof *r);
    r->seed = (uint32_t)(*k->seed + 0.5f);
    for (i = 0; i < k->n; i++)
        r->v[i] = *k->rows[i];
}

/* The rows as a run had them. The presets go to Custom: one shown again
 * would be taken as just picked, and set rows of its own. */
static void ts2_runs_apply(int kind, const Ts2Run *r)
{
    const Ts2RunKind *k = &k_runs[kind];
    int i;
    for (i = 0; i < k->n; i++)
        *k->rows[i] = r->v[i];
    for (i = 0; i < 2; i++)
        if (k->preset[i])
            *k->preset[i] = 0.0f;
    *k->seed = (float)r->seed;
    *k->type = k->fixed;
}

static void ts2_runs_texts(int kind)
{
    if (g_runs[kind].at >= g_runs[kind].n)
        g_runs[kind].at = g_runs[kind].n ? g_runs[kind].n - 1 : 0;
    if (g_runs[kind].typed)
        snprintf(g_runs[kind].typed_text, sizeof g_runs[kind].typed_text, "%u", g_runs[kind].typed);
    else
        snprintf(g_runs[kind].typed_text, sizeof g_runs[kind].typed_text, "Type 1 to 999999");
    if (!g_runs[kind].n) {
        snprintf(g_runs[kind].pick_text, sizeof g_runs[kind].pick_text, "None yet");
        g_runs[kind].seed_text[0] = 0;
        return;
    }
    snprintf(g_runs[kind].pick_text, sizeof g_runs[kind].pick_text, "%d: %.16s", g_runs[kind].at + 1,
             g_runs[kind].run[g_runs[kind].at].name);
    snprintf(g_runs[kind].seed_text, sizeof g_runs[kind].seed_text, "%u", g_runs[kind].run[g_runs[kind].at].seed);
}

/* ── The file ── A line each: kind, r (a run) or n (the rows now), how many
 * rows, the seed, the rows, the name to the line's end. A line of another
 * number of rows is from another build and is passed over. */
static int ts2_runs_line(char *line)
{
    char what, *p, *end;
    int kind, rows, used = 0, i;
    Ts2Run r;

    memset(&r, 0, sizeof r);
    if (sscanf(line, "%d %c %d %u%n", &kind, &what, &rows, &r.seed, &used) != 4 || !used || kind < 0 ||
        kind > 1 || rows != k_runs[kind].n || !r.seed || r.seed > RUNS_SEED_MOST)
        return 0;
    for (p = line + used, i = 0; i < rows; i++, p = end) {
        r.v[i] = strtof(p, &end);
        if (end == p || !(r.v[i] >= 0.0f && r.v[i] <= 150.0f))
            return 0;
    }
    while (*p == ' ')
        p++;
    p[strcspn(p, "\r\n")] = 0;
    snprintf(r.name, sizeof r.name, "%s", p);
    if (what == 'n') {
        float type = *k_runs[kind].type;
        ts2_runs_apply(kind, &r);
        if (strstr(r.name, "random"))
            type = 1.0f - k_runs[kind].fixed;
        else
            type = k_runs[kind].fixed;
        *k_runs[kind].type = type;
        g_runs[kind].own = 1;
    } else if (what == 'r' && g_runs[kind].n < RUNS_KEEP)
        g_runs[kind].run[g_runs[kind].n++] = r;
    else
        return 0;
    return 1;
}

static void ts2_runs_put(FILE *f, int kind, char what, const Ts2Run *r)
{
    int i;
    fprintf(f, "%d %c %d %u", kind, what, k_runs[kind].n, r->seed);
    for (i = 0; i < k_runs[kind].n; i++)
        fprintf(f, " %g", (double)r->v[i]);
    fprintf(f, " %s\n", r->name);
}

static int ts2_runs_write(const char *path)
{
    char tmp[640];
    Ts2Run now;
    FILE *f;
    int kind, i, ok;

    snprintf(tmp, sizeof tmp, "%s.new", path);
    if (!(f = fopen(tmp, "w")))
        return 0;
    fprintf(f, "# The randomizers' last runs, newest first; delete this file to forget them.\n");
    for (kind = 0; kind < 2; kind++) {
        if (g_runs[kind].own) {
            ts2_runs_now(kind, &now);
            snprintf(now.name, sizeof now.name, "%s",
                     fabsf(*k_runs[kind].type - k_runs[kind].fixed) < 0.5f ? "fixed" : "random");
            if (now.seed)
                ts2_runs_put(f, kind, 'n', &now);
        }
        for (i = 0; i < g_runs[kind].n; i++)
            ts2_runs_put(f, kind, 'r', &g_runs[kind].run[i]);
    }
    ok = !ferror(f);
    if (fclose(f))
        ok = 0;
#ifdef _WIN32
    if (ok)
        remove(path);                   /* rename does not replace there */
#endif
    return ok && rename(tmp, path) == 0;
}

static void ts2_runs_read(const char *path)
{
    char line[1024];
    FILE *f = fopen(path, "r");
    int n = 0;
    if (!f)
        return;
    while (fgets(line, sizeof line, f))
        if (line[0] != '#')
            n += ts2_runs_line(line);
    fclose(f);
    fprintf(stderr, "[TS2] randomizer runs: %d Story, %d maps kept (%d lines, %s)\n", g_runs[0].n,
            g_runs[1].n, n, path);
}

static uint32_t ts2_runs_sum(void)
{
    uint32_t h = 2166136261u;
    int kind, i;
    size_t b;
    for (kind = 0; kind < 2; kind++) {
        const uint8_t *p = (const uint8_t *)g_runs[kind].run;
        for (b = 0; b < sizeof(Ts2Run) * (size_t)g_runs[kind].n; b++)
            h = (h ^ p[b]) * 16777619u;
        h = (h ^ (uint32_t)(g_runs[kind].n * 2 + g_runs[kind].own)) * 16777619u;
        if (g_runs[kind].own) {
            Ts2Run now;
            ts2_runs_now(kind, &now);
            now.name[0] = *k_runs[kind].type > 0.5f;
            for (i = 0, p = (const uint8_t *)&now; i < (int)sizeof now; i++)
                h = (h ^ p[i]) * 16777619u;
        }
    }
    return h;
}

/* A run just made: first in its list, moved there if it was in it. */
static void ts2_runs_add(int kind, const Ts2Run *r)
{
    int i, n = g_runs[kind].n;
    for (i = 0; i < n; i++)
        if (g_runs[kind].run[i].seed == r->seed && !memcmp(g_runs[kind].run[i].v, r->v, sizeof r->v))
            break;
    if (i == n) {
        if (n == RUNS_KEEP)
            i = n - 1;
        else
            g_runs[kind].n++;
    }
    memmove(&g_runs[kind].run[1], &g_runs[kind].run[0], sizeof(Ts2Run) * (size_t)i);
    g_runs[kind].run[0] = *r;
    g_runs[kind].at = 0;
    ts2_runs_texts(kind);
}

/* A Story level started. Each time's weapon set does not come from the
 * seed: the run keeps the one it was. */
static void ts2_runs_story(uint32_t level, uint32_t seed, int theme)
{
    static const struct { uint8_t level; const char *name; } k_names[] = {
        { 20, "Chicago" }, { 31, "Atom Smasher" }, { 32, "Wild West" }, { 34, "Notre Dame" },
        { 35, "Siberia" }, { 38, "NeoTokyo" }, { 39, "Space Station" }, { 40, "Planet X" },
        { 41, "Robot Factory" }, { 48, "Aztec Ruins" }
    };
    Ts2Run r;
    size_t i;

    if (g_rando_env > 0 || !seed || seed > RUNS_SEED_MOST)
        return;
    ts2_runs_now(0, &r);
    r.seed = seed;
    if (r.v[0] > 1.5f && r.v[0] < 2.5f)
        r.v[0] = theme >= 0 ? (float)(theme + 3) : 0.0f;
    snprintf(r.name, sizeof r.name, "Level %u", level);
    for (i = 0; i < sizeof k_names / sizeof k_names[0]; i++)
        if (k_names[i].level == level)
            snprintf(r.name, sizeof r.name, "%s", k_names[i].name);
    ts2_runs_add(0, &r);
}

/* A map's rows, as they were at the press, and the map once it is saved. */
static Ts2Run g_runs_press;
static void ts2_runs_pressed(void) { ts2_runs_now(1, &g_runs_press); }
static void ts2_runs_made(uint32_t seed, const char *name)
{
    Ts2Run r = g_runs_press;
    if (!seed || seed > RUNS_SEED_MOST)
        return;
    r.seed = seed;
    snprintf(r.name, sizeof r.name, "%.31s", name);
    ts2_runs_add(1, &r);
}

/* Seeds run 1 to 999999, round. */
static uint32_t ts2_runs_next(uint32_t seed) { return seed >= RUNS_SEED_MOST ? 1u : seed + 1u; }

static void ts2_runs_menu(int page)
{
    static const char *const k_keys[12] = { "1", "2", "3", "4", "5", "6", "7", "8", "9", "Clear", "0", "Set seed" };
    int kind = page - 1, i;

    ts2_runs_texts(kind);
    xbox_vr_page_text(page, "TYPE A SEED", "Typed", g_runs[kind].typed_text);
    for (i = 0; i < 12; i++)
        xbox_vr_page_button(page, "TYPE A SEED", k_keys[i], &g_runs[kind].key[i], "");
    xbox_vr_page_shown_when(page, "TYPE A SEED", k_runs[kind].type, k_runs[kind].fixed);
    xbox_vr_page_picker(page, "RECENT RUNS", "Run", &g_runs[kind].moves, g_runs[kind].pick_text);
    xbox_vr_page_text(page, "RECENT RUNS", "Its seed", g_runs[kind].seed_text);
    xbox_vr_page_button(page, "RECENT RUNS", "Use this run", &g_runs[kind].use, g_runs[kind].said);
    xbox_vr_page_button(page, "RECENT RUNS", kind ? "Make last again" : "Replay last", &g_runs[kind].again,
                        g_runs[kind].again_said);
    xbox_vr_row_help("Typed", "The seed typed so far, one to six digits. Set seed makes it the SEED above.");
    xbox_vr_row_help("Set seed", "Makes the typed number the seed.");
    xbox_vr_row_help("Clear", "Starts the typed number again.");
    xbox_vr_row_help("Run", "The last eight, newest first. Each is kept with its seed and every setting "
                            "that made it what it was.");
    xbox_vr_row_help("Its seed", "The seed of the run shown. A friend needs the same settings too.");
    xbox_vr_row_help("Use this run", "Sets the seed and every setting as that run had them, with the seed "
                                     "type on Fixed.");
    xbox_vr_row_help("Replay last", "The newest run's seed and settings again, from the next level start or "
                                    "restart.");
    xbox_vr_row_help("Make last again", "Makes the newest map again from its seed and settings. If you have "
                                        "changed that map since, yours is set aside in DELETED on the SAVES "
                                        "page, not lost.");
}

/* Each frame and each menu tick, before the rows are read. */
static void ts2_runs_poll(void)
{
    static char path[600];
    int kind, i, d;

    if (!g_runs_loaded) {
        char dir[512];
        if (!recomp_config_user_dir(dir, sizeof dir) || !dir[0])
            return;                     /* the folder is not known yet */
        g_runs_loaded = 1;
        snprintf(path, sizeof path, "%s/ts2_runs.conf", dir);
        ts2_runs_read(path);
        for (kind = 0; kind < 2; kind++)
            ts2_runs_texts(kind);
        g_runs_kept = ts2_runs_sum();
    }
    for (kind = 0; kind < 2; kind++) {
        int text = 0;
        for (i = 0; i < 12; i++) {
            if (g_runs[kind].key[i] == g_runs[kind].key_done[i])
                continue;
            g_runs[kind].key_done[i] = g_runs[kind].key[i];
            text = 1;
            if (i == 9)
                g_runs[kind].typed = 0;
            else if (i == 11) {
                if (!g_runs[kind].typed)
                    continue;
                *k_runs[kind].seed = (float)g_runs[kind].typed;
                g_runs[kind].typed = 0;
                g_runs[kind].own = 1;
            } else if (g_runs[kind].typed < 100000u)
                g_runs[kind].typed = 10u * g_runs[kind].typed + (i == 10 ? 0u : (uint32_t)i + 1u);
        }
        if ((d = g_runs[kind].moves) != 0) {
            g_runs[kind].moves = 0;
            text = 1;
            if (g_runs[kind].n)
                g_runs[kind].at = ((g_runs[kind].at + d) % g_runs[kind].n + g_runs[kind].n) % g_runs[kind].n;
            g_runs[kind].said[0] = g_runs[kind].again_said[0] = 0;
        }
        if (g_runs[kind].use != g_runs[kind].use_done) {
            g_runs[kind].use_done = g_runs[kind].use;
            if (g_runs[kind].n) {
                ts2_runs_apply(kind, &g_runs[kind].run[g_runs[kind].at]);
                g_runs[kind].own = 1;
            }
            snprintf(g_runs[kind].said, sizeof g_runs[kind].said, g_runs[kind].n ? "set" : "none yet");
        }
        if (g_runs[kind].again != g_runs[kind].again_done) {
            g_runs[kind].again_done = g_runs[kind].again;
            if (g_runs[kind].n) {
                ts2_runs_apply(kind, &g_runs[kind].run[0]);
                g_runs[kind].own = 1;
                if (kind) {
                    g_mg_several = 0.0f;
                    g_mg_presses++;
                }
            }
            snprintf(g_runs[kind].again_said, sizeof g_runs[kind].again_said,
                     !g_runs[kind].n ? "none yet" : kind ? "making" : "at next start");
        }
        if (text)
            ts2_runs_texts(kind);
    }
    if (ts2_runs_sum() == g_runs_kept)
        g_runs_due = 0;
    else if (!g_runs_due)
        g_runs_due = time(NULL) + 1;    /* written once, not at each step of a row */
    else if (time(NULL) >= g_runs_due) {
        g_runs_due = 0;
        g_runs_kept = ts2_runs_sum();
        if (!ts2_runs_write(path))
            fprintf(stderr, "[TS2] randomizer runs: %s could not be written\n", path);
    }
}
#endif
