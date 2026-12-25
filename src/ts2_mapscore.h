/* How good a MapMaker layout is to play, for BEST OF: 0 to 100. Included by
 * recomp_manual.c after the generator's layout and items.
 *
 * The map as tiles joined at the doorways one can walk through, a step the
 * distance between two tiles' middles, in cells. Every layout has already
 * passed the checks a map must pass; this only tells good from better:
 *   30 no choke points: tiles that three or more others can only be reached
 *      through
 *   15 few dead ends
 *   20 every start at least four cells' walk from the next
 *   20 a gun about as near to one start as to another
 *   10 the same for the two teams
 *    5 as big as asked for */
#ifndef TS2_MAPSCORE_H
#define TS2_MAPSCORE_H

static float g_mg_walk[MG_TILES][MG_TILES];

static int ts2_mg_reach(int from, int without, uint8_t *seen)
{
    int stack[MG_TILES], n = 0, got = 0, j;
    memset(seen, 0, MG_TILES);
    seen[from] = 1;
    stack[n++] = from;
    while (n) {
        int i = stack[--n];
        got++;
        for (j = 0; j < g_ml.n; j++)
            if (j != without && !seen[j] && i != j && g_mg_walk[i][j] < 1e8f) {
                seen[j] = 1;
                stack[n++] = j;
            }
    }
    return got;
}

static float ts2_mg_nearest(const int16_t *type, const uint32_t *tile, int items, int from, int self, int lo, int hi)
{
    float best = 1e9f;
    int i;
    for (i = 0; i < items; i++)
        if (i != self && type[i] >= lo && type[i] <= hi && tile[i] < (uint32_t)g_ml.n &&
            g_mg_walk[from][tile[i]] < best)
            best = g_mg_walk[from][tile[i]];
    return best;
}

static float ts2_mg_score(const int16_t *type, const uint32_t *tile, int items, int target)
{
    uint8_t seen[MG_TILES];
    int n = g_ml.n, i, j, k, chokes = 0, dead = 0, starts = 0, close = 0, team_n[2] = { 0, 0 };
    float far = 1.0f, lo = 1e9f, hi = 0.0f, team[2] = { 0, 0 }, score;

    if (n < 2 || n > MG_TILES)
        return 0.0f;
    for (i = 0; i < n; i++)
        for (j = 0; j < n; j++)
            g_mg_walk[i][j] = i == j ? 0.0f : 1e9f;
    for (i = 0; i < n; i++) {
        MgDoor dd[16];
        int nd = ts2_mg_doors(i, dd), ways = 0;
        const MgDef *a = &g_mg_def[g_ml.t[i].type][g_ml.t[i].rot];
        uint8_t met[MG_TILES] = { 0 };
        for (k = 0; k < nd; k++) {
            const MgDoor *d = &dd[k];
            int w = g_ml.owner[ts2_mg_key(k_mg_opp[d->side], d->lvl, d->line, d->start, d->wid)];
            const MgDef *b;
            float x, z, l;
            if (!w || !ts2_mg_live(d))
                continue;
            j = (w - 1) / 16;
            if (j == i || j >= n || g_mg_group[g_ml.t[j].type][(w - 1) % 16] != g_ml.t[j].reach || met[j])
                continue;
            met[j] = 1;
            ways++;
            b = &g_mg_def[g_ml.t[j].type][g_ml.t[j].rot];
            x = (float)g_ml.t[i].x + 0.5f * (float)a->w - (float)g_ml.t[j].x - 0.5f * (float)b->w;
            z = (float)g_ml.t[i].z + 0.5f * (float)a->d - (float)g_ml.t[j].z - 0.5f * (float)b->d;
            l = (float)(g_ml.t[i].l - g_ml.t[j].l);
            g_mg_walk[i][j] = g_mg_walk[j][i] = sqrtf(x * x + z * z + l * l);
        }
        dead += ways < 2;
    }
    /* chokes, while the table is still one doorway a step */
    for (i = 0; i < n; i++) {
        int cut = 0, left[MG_TILES], part;
        for (j = 0; j < n; j++)
            left[j] = j != i;
        for (j = 0, part = 0; j < n; j++) {
            int got;
            if (!left[j])
                continue;
            got = ts2_mg_reach(j, i, seen);
            for (k = 0; k < n; k++)
                if (seen[k])
                    left[k] = 0;
            part++;
            cut += got >= 3;
        }
        chokes += part > 1 && cut > 1;
    }
    for (k = 0; k < n; k++)
        for (i = 0; i < n; i++)
            for (j = 0; j < n; j++)
                if (g_mg_walk[i][k] + g_mg_walk[k][j] < g_mg_walk[i][j])
                    g_mg_walk[i][j] = g_mg_walk[i][k] + g_mg_walk[k][j];
    for (i = 0; i < n; i++)
        for (j = 0; j < n; j++)
            if (g_mg_walk[i][j] < 1e8f && g_mg_walk[i][j] > far)
                far = g_mg_walk[i][j];
    for (i = 0; i < items; i++) {
        float gun;
        if (type[i] < 0 || type[i] > 2 || tile[i] >= (uint32_t)n)
            continue;
        starts++;
        close += ts2_mg_nearest(type, tile, items, (int)tile[i], i, 0, 2) < 4.0f;
        gun = ts2_mg_nearest(type, tile, items, (int)tile[i], -1, 10, 14);
        if (gun > 1e8f)
            continue;                   /* no guns on the map: all alike */
        lo = gun < lo ? gun : lo;
        hi = gun > hi ? gun : hi;
        if (type[i]) {
            team[type[i] - 1] += gun;
            team_n[type[i] - 1]++;
        }
    }
    score = 30.0f * (1.0f - (float)chokes / (float)n) + 15.0f * (1.0f - (float)dead / (float)n);
    score += starts > 1 ? 20.0f * (1.0f - (float)close / (float)starts) : 20.0f;
    score += hi > lo ? 20.0f * (1.0f - (hi - lo) / far) : 20.0f;
    if (team_n[0] && team_n[1]) {
        float d = fabsf(team[0] / (float)team_n[0] - team[1] / (float)team_n[1]) / far;
        score += 10.0f * (1.0f - (d < 1.0f ? d : 1.0f));
    } else
        score += 10.0f;
    return score + 5.0f * (n < target ? (float)n / (float)target : 1.0f);
}
#endif
