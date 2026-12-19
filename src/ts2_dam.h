/* USA 1.0 (addresses documented in config/us/overrides.inc).
 * Arcade Custom already iterates slot 17, but its unlock field is zero.
 * Leave the table size, selection action, profile indices and Story intact. */
enum {
    DAM_ROW = 0x2BD588 + 17 * 0x30, DAM_NAME = 0x698, DAM_LEVEL = 35,
    DAM_ARCADE = 0x2F8DA8, DAM_TEXTURE = 0xE5,
    DAM_TEXTURE_ENTRY = 0x2BF394 + DAM_TEXTURE * 16,
    DAM_MENU_MASK = 2, DAM_DM_MASK = 4
};

static uint32_t ts2_dam_layout, ts2_dam_label;

static int ts2_dam_custom(void)
{
    uint32_t rule = TS2_MEM32(0x35C42C);
    return TS2_MEM32(0x35C40C) == 5 && (rule == 3 || rule == 4) &&
           !TS2_MEM32(0x39A798);  /* local Deathmatch / Team Deathmatch */
}

/* Both rules use mode bit 4. The existing Arcade descriptor supplies the
 * scenery, doors and snow. Its five starts and sparse test weapon set
 * are replaced on a private copy. All positions are level35.raw pad IDs. */
static int ts2_dam_prepare(void)
{
    static const uint32_t pads[] = {
        1011, 1016, 1023, 1029, 1032, 1416, 1418, 1419, /* west yard */
        1035, 1046, 1049, 1051, 1345,                  /* east yard */
        1362, 1367, 1420                                /* guard posts */
    };
    static const struct { uint16_t pad, type, slot; } pickups[] = {
        /* Slot numbers follow the player's chosen Arcade weapon set. */
        {1013,2,0}, {1026,2,0}, {1036,2,0}, {1045,2,0},
        {1024,2,1}, {1034,2,1}, {1048,2,1}, {1364,2,1},
        {1020,2,2}, {1030,2,2}, {1043,2,2},
        {1040,2,3}, {1359,2,3}, {1031,2,4},
        {1057,8,0}, {1354,8,0}, {1058,16,2}, {1047,16,2}
    };
    enum {
        STARTS = sizeof pads / sizeof pads[0], ITEMS = sizeof pickups / sizeof pickups[0],
        DESC_SIZE = 0xC8, ITEM_OFFSET = DESC_SIZE + STARTS * 0x14
    };
    uint32_t i, va;
    if (ts2_dam_layout)
        return 1;
    if (TS2_MEM32(DAM_ROW) != DAM_NAME || TS2_MEM32(DAM_ROW + 4) != DAM_LEVEL ||
        TS2_MEM32(0x2D109C) != DAM_ARCADE || TS2_MEM32(DAM_ARCADE) != DAM_DM_MASK ||
        TS2_MEM32(DAM_ARCADE + 0x14) != 0x2F8240 || TS2_MEM32(DAM_ARCADE + 0x24) != 0x2F81D8)
        return 0;
    if (!ts2_dam_label)
        ts2_dam_label = ts2_guest_string("Siberia Dam");
    if (!ts2_dam_label)
        return 0;
    va = xbox_HeapAlloc(ITEM_OFFSET + ITEMS * 0x20, 16);
    if (!va)
        return 0;
    memcpy(TS2_PTR8(va), TS2_PTR8(DAM_ARCADE), DESC_SIZE);
    TS2_MEM32(va + 4) = 36; /* Ice Station defaults, five weapons */
    TS2_MEM32(va + 8) = 32; /* Ice Station bot roster */
    TS2_MEM32(va + 0x14) = va + ITEM_OFFSET;
    TS2_MEM32(va + 0x18) = ITEMS;
    TS2_MEM32(va + 0x24) = va + DESC_SIZE;
    TS2_MEM32(va + 0x28) = STARTS;
    for (i = 0; i < STARTS; ++i) {
        uint32_t start[5] = { DAM_DM_MASK, pads[i], 3, 0, 0 };
        memcpy(TS2_PTR8(va + DESC_SIZE + i * sizeof start), start, sizeof start);
    }
    for (i = 0; i < ITEMS; ++i) {
        uint32_t item[8] = { DAM_DM_MASK, pickups[i].type, pickups[i].slot,
                             0, UINT32_MAX, 0, pickups[i].pad, 0 };
        memcpy(TS2_PTR8(va + ITEM_OFFSET + i * sizeof item), item, sizeof item);
    }
    ts2_dam_layout = va;
    return 1;
}

static uint32_t ts2_dam_descriptor(uint32_t original)
{
    if (original == DAM_ARCADE && ts2_dam_custom() && ts2_dam_prepare())
        return ts2_dam_layout;
    return original;
}

static void ts2_dam_selector(void (*build)(void))
{
    uint32_t table, name, lang = TS2_MEM32(0x3864FC);
    if (!ts2_dam_custom() || TS2_MEM32(DAM_ROW + 0x1C) || !ts2_dam_prepare() ||
        lang >= 5 || !ts2_vr_ok(table = TS2_MEM32(0x335EA8 + 4 * lang), 4 * (DAM_NAME + 1))) {
        build();
        return;
    }
    /* 0x94459 copies the string pointer. The preview callback looks up
     * the texture later, so its index stays live until the next mount. */
    if (TS2_MEM32(DAM_TEXTURE_ENTRY) & DAM_MENU_MASK)
        TS2_MEM32(DAM_ROW + 8) = (int32_t)TS2_MEM32(DAM_TEXTURE_ENTRY + 8) >= 0
                                  ? DAM_TEXTURE : UINT32_MAX;
    name = TS2_MEM32(table + 4 * DAM_NAME);
    TS2_MEM32(table + 4 * DAM_NAME) = ts2_dam_label;
    TS2_MEM32(DAM_ROW + 0x1C) = 1;
    build();
    TS2_MEM32(DAM_ROW + 0x1C) = 0;
    TS2_MEM32(table + 4 * DAM_NAME) = name;
}

/* Menu 101 has no Dam thumbnail. Mount the Story selector's streaming
 * P8CK behind it, exposing only that single directory entry. The game
 * closes the handle with all other packs on the next scene transition. */
static void ts2_dam_preview(void)
{
    static const char image[] = "textures/misc/lvim_dam1d.xbt";
    static uint32_t path;
    uint32_t n = TS2_MEM32(0x3585D8), rec, dir, count, i;
    struct recomp_cpu saved;
    char magic[4];
    FILE *file;

    if (TS2_MEM32(DAM_ROW) != DAM_NAME || TS2_MEM32(DAM_ROW + 4) != DAM_LEVEL)
        return;
    if (TS2_MEM32(DAM_TEXTURE_ENTRY) & DAM_MENU_MASK) {
        TS2_MEM32(DAM_TEXTURE_ENTRY) &= ~DAM_MENU_MASK;
        TS2_MEM32(DAM_ROW + 8) = UINT32_MAX;
    }
    if (TS2_MEM32(k_ts2_rando.level) != 101 || n >= 25 || !n || TS2_MEM32(0x39A798))
        return;
    file = xbox_guest_fopen("\\Device\\CdRom0\\data\\arcade\\l_105.pak", "rb");
    if (!file)
        return;
    if (fread(magic, 1, 4, file) != 4 || memcmp(magic, "P8CK", 4)) {
        fclose(file);
        return;
    }
    fclose(file);
    if (!path)
        path = ts2_guest_string("host0:data/arcade/l_105.pak");
    if (!path)
        return;
    saved = g_cpu;
    g_esp -= 16;
    TS2_MEM32(g_esp) = 0;
    TS2_MEM32(g_esp + 4) = path;
    TS2_MEM32(g_esp + 8) = 0;
    TS2_MEM32(g_esp + 12) = 1;
    k_ts2_rando.mount();
    g_cpu = saved;
    if (TS2_MEM32(0x3585D8) != n + 1)
        return;
    rec = 0x3585F8 + 32 * n;
    dir = TS2_MEM32(rec + 0x18);
    count = TS2_MEM32(rec + 0x0C);
    TS2_MEM32(rec + 0x18) = TS2_MEM32(rec + 0x0C) = 0;
    if (count > 20000 || !ts2_vr_ok(dir, 12 * count))
        return;
    for (i = 0; i < count; ++i) {
        uint32_t entry = dir + 12 * i, name = TS2_MEM32(entry);
        if (ts2_vr_ok(name, sizeof image) && !memcmp(TS2_PTR8(name), image, sizeof image)) {
            TS2_MEM32(rec + 0x18) = entry;
            TS2_MEM32(rec + 0x0C) = 1;
            TS2_MEM32(DAM_TEXTURE_ENTRY) |= DAM_MENU_MASK;
            return;
        }
    }
}
