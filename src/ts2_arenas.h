/* USA 1.0 (addresses documented in config/us/overrides.inc).
 * Arcade Custom already iterates stage slots 17 and 18, but their unlock
 * fields are zero. Leave the table size, selection action, profile indices
 * and Story intact. An arena past those two has a row of its own outside the
 * table (ts2_arena_row) and joins the list as it is built. */
enum {
    ARENA_ROWS = 0x2BD588, ARENA_TEXTURES = 0x2BF394, ARENA_SETS = 0x2CF858,
    ARENA_MENU_MASK = 2, ARENA_RULES = 0x2BD1F4,
    /* The bit each kind of match needs in a level, start, pickup, door or prop.
     * Deathmatch's also serves Elimination, Shrink, Vampire, Thief,
     * Regeneration, Leech and Gladiator; the tag's, Flame Tag and Virus.
     * Assault (0x10) is not here: its maps have scripted objectives. */
    ARENA_BAGTAG_MASK = 1, ARENA_CTB_MASK = 2, ARENA_DM_MASK = 4,
    ARENA_TAG_MASK = 0x20, ARENA_ZONES_MASK = 0x40, ARENA_ALL_MASK = 0x67,
    ARENA_TEAM_STARTS = 6, ARENA_ZONES = 5, ARENA_SPEEDS = 4,
    ARENA_MODE_ITEMS = 1 + 2 + ARENA_ZONES + ARENA_SPEEDS,
    ARENA_DESC_SIZE = 0xC8, ARENA_START_SIZE = 0x14, ARENA_ITEM_SIZE = 0x20,
    ARENA_DOOR_SIZE = 0x58, ARENA_PROP_SIZE = 0x34, ARENA_SET_SIZE = 0x44, ARENA_GUNS = 5,
    ARENA_MAX_PADS = 2048
};

typedef struct { uint16_t pad, type, slot; } Ts2ArenaItem;
typedef struct { uint32_t source; float x, y, z, yaw; uint32_t pad; } Ts2ArenaGate;
typedef struct { uint32_t room; float z; } Ts2ArenaEdge;
/* What the other modes add, as the game's own maps have them. */
typedef struct {
    uint16_t bag, base[2];
    uint16_t team[2][ARENA_TEAM_STARTS];    /* starts by each base */
    uint16_t zones[ARENA_ZONES], speeds[ARENA_SPEEDS];  /* 0: none */
} Ts2ArenaModes;
typedef struct {
    uint32_t row, name, level;          /* stage slot (0: a row of its own), its name text, level */
    const char *label;                  /* shown instead of the name text */
    uint32_t entry, arcade;             /* level table's Arcade field, its value */
    uint32_t stock_items, stock_starts; /* the descriptor's own, as a check */
    uint32_t texture;                   /* stage picture's texture id */
    const char *image;                  /* its file in l_105.pak */
    uint32_t guns[ARENA_GUNS];          /* default weapons, slot by slot */
    uint32_t story_set;                 /* the Story level's weapon set, where they come from */
    uint32_t bots;                      /* default bot roster */
    const uint16_t *starts; uint32_t start_count;
    const Ts2ArenaItem *items; uint32_t item_count;
    const Ts2ArenaGate *gates; uint32_t gate_count; /* 0: the stock doors */
    uint32_t doors;                     /* the level's door table they are copied from */
    const char *door_pack, *door_path, *door_model; /* a pack to open for their model */
    uint64_t rooms;                     /* pad rooms in play, 0 for all */
    Ts2ArenaEdge edges[2];              /* rooms in play only on this side (z above) */
    const char *pack, *pack_path;       /* the Story pack, where the level has no Arcade one */
    const uint8_t *props; uint32_t prop_count;      /* Story scenery to keep */
    uint32_t prop_table, prop_stock;    /* the table it is in, 0 for the descriptor's own */
    const Ts2ArenaGate *blocks; uint32_t block_count; /* and more of it, placed */
    const Ts2ArenaModes *modes;         /* NULL: only the modes Deathmatch's bit serves */
    uint32_t door_flags;                /* the doors' behaviour, 0 for the copied door's */
} Ts2Arena;

/* All positions are pad IDs from the level's own levelNN.raw. Item types:
 * 2 is a weapon, whose slot follows the player's chosen Arcade weapon set. */
static const uint16_t k_dam_starts[] = {
    1011, 1016, 1023, 1029, 1032, 1416, 1418, 1419, /* west yard */
    1035, 1046, 1049, 1051, 1345,                  /* east yard */
    1362, 1367, 1420                                /* guard posts */
};
static const Ts2ArenaItem k_dam_items[] = {
    {1013,2,0}, {1026,2,0}, {1036,2,0}, {1045,2,0},
    {1024,2,1}, {1034,2,1}, {1048,2,1}, {1364,2,1},
    {1020,2,2}, {1030,2,2}, {1043,2,2},
    {1040,2,3}, {1359,2,3}, {1031,2,4},
    {1057,8,0}, {1354,8,0}, {1058,16,2}, {1047,16,2}
};

/* The first seven starts and all but one of the weapons are where the
 * level's unused Arcade layout has them. Its other weapon, on pad 1372, is
 * past the gates and moves to 1374. */
static const uint16_t k_west_starts[] = {
    1271, 1405, 1281, 1382, 1264, 1388, 1276,
    1268, 1377,                                     /* ledge by the gates */
    1551, 1521,                                     /* camp and its cabin */
    1290, 1294,                                     /* ramps down the shaft */
    1411, 1425, 1568                                /* mine floor */
};
static const Ts2ArenaItem k_west_items[] = {
    {1270,2,0}, {1426,2,0}, {1292,2,0}, {1267,2,0},
    {1374,2,1}, {1400,2,1},
    {1273,2,2}, {1295,2,2}, {1416,2,2},
    {1391,2,3}, {1288,2,3}, {1381,2,4},
    {1589,8,0}, {1524,8,0}, {1396,16,2}, {1284,16,2}
};
/* The one way out to the rest of the level is the rail tunnel. Two of the
 * level's own double gates (door 2), locked as Story has them until a
 * script opens them, stand end to end behind its mouth. Each is 3.0 wide
 * from its origin; the outer ends are inside the rock. */
static const Ts2ArenaGate k_west_gates[] = {
    {2, -11.475f, 0.0f, -11.923f, 257.0f, 1373},
    {2, -12.150f, 0.0f,  -9.000f, 257.0f, 1373}
};

/* Notre Dame's nave, west tower and loft. The upper galleries and the crypt
 * are left out: long dead ends that never see the nave. The two ways to them
 * are arches of the same width, 2.0, one at each end of the west aisle.
 * Story's own locked door (door 2) already fills the north one; the same
 * door stands at the same depth in the south one. Its model is only in the
 * Story pack; its texture is in the Arcade one too. */
static const uint16_t k_notre_starts[] = {
    1433, 1201,                                     /* loft */
    1073, 1434,                                     /* west tower */
    1016, 1014, 1030, 1034,                         /* west aisle */
    1057, 1061, 1090, 1364, 1425,                   /* nave */
    1019, 1042, 1088                                /* choir side */
};
static const Ts2ArenaItem k_notre_items[] = {
    {1421,2,0}, {1066,2,0}, {1085,2,0}, {1028,2,0},
    {1081,2,1}, {1024,2,1}, {1063,2,1}, {1022,2,1},
    {1048,2,2}, {1071,2,2}, {1039,2,2},
    {1080,2,3}, {1059,2,3}, {1214,2,4},
    {1196,8,0}, {1046,8,0}, {1370,16,2}, {1005,16,2}
};
static const Ts2ArenaGate k_notre_gates[] = {
    {2,  -7.92f, 0.66f, 66.97f, 0.0f, 1009},
    {2, -13.24f, 0.66f, -4.50f, 0.0f, 1029}
};

/* Chicago's two middle streets, the bar and pool room between them and the
 * flat above. The way north is a street 11.2 wide: two of the level's own
 * iron gates (door 4, 6.64 wide about its origin) stand end to end across
 * it, their outer ends inside the buildings. Doorways to the storeroom and
 * the warehouse are shut with the blocked door the level has for the first
 * (prop 108, 2.0 wide); a second one stands in the other. The club is not
 * here: a chain of rooms with one way in, two streets further on. */
static const uint16_t k_chicago_starts[] = {
    1230, 1556, 1220,                               /* first street, west */
    1537, 1041,                                     /* and east */
    1551, 1629, 1159, 1592,                         /* middle street */
    1585, 1634, 1293, 1135,                         /* north end */
    1304, 1635, 1387                                /* bar, pool room, flat */
};
static const Ts2ArenaItem k_chicago_items[] = {
    {1033,2,0}, {1511,2,0}, {1547,2,0}, {1590,2,0},
    {1136,2,1}, {1222,2,1}, {1207,2,1}, {1170,2,1},
    {1468,2,2}, {1541,2,2}, {1155,2,2},
    {1452,2,3}, {1531,2,3}, {1294,2,4},
    {1450,8,0}, {1507,8,0}, {1059,16,2}, {1544,16,2}
};
static const Ts2ArenaGate k_chicago_gates[] = {
    {4, 49.60f, 0.28f, -103.7f, 0.0f, 1136},
    {4, 56.24f, 0.28f, -103.7f, 0.0f, 1135}
};
/* Bar and flat furniture, hydrants, phone booths and bins. Left in Story:
 * the warehouse doors a script opens, the powder barrel, and the pool balls,
 * which report to the script. */
static const uint8_t k_chicago_props[] = {
    29, 64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79, 80,
    81, 82, 83, 84, 85, 86, 87, 88, 89, 90, 91, 92, 99, 100, 101, 102, 103,
    104, 105, 106, 107, 108, 150, 151, 152, 153, 154, 155, 159, 161, 163,
    165, 166, 167, 168, 169, 170, 171, 172
};
static const Ts2ArenaGate k_chicago_blocks[] = {
    {108, 5.33f, 0.0f, -4.0f, 90.0f, 0}
};

/* NeoTokyo's streets, from the arcades to the raised bridge that ends the
 * road, with the walkway over them and the passage under them. The police
 * station and the sewer are left out: long dead ends. The two ways to them
 * are shut with the level's own sliding doors (door 1, 2.22 wide about its
 * origin, 2.43 high): three across the tunnel below the steps, and two by two
 * in the passage's far mouth, which is 3 high. */
static const uint16_t k_neo_starts[] = {
    1057, 1004,                                     /* the arcades */
    1071, 1075, 1292, 1104, 1108, 1140, 1128,       /* the road west and north */
    1018, 1013, 1217,                               /* the walkway and balcony */
    1026, 1035, 1048, 1224                          /* the steps and the passage */
};
static const Ts2ArenaItem k_neo_items[] = {
    {1130,2,0}, {1036,2,0}, {1226,2,0}, {1293,2,0},
    {1086,2,1}, {1106,2,1}, {1150,2,1}, {1276,2,1},
    {1014,2,2}, {1049,2,2}, {1096,2,2},
    {1024,2,3}, {1218,2,3}, {1070,2,4},
    {1208,8,0}, {1294,8,0}, {1033,16,2}, {1119,16,2}
};
static const Ts2ArenaGate k_neo_gates[] = {
    {1, -5.30f, -3.20f,  37.00f, 0.0f, 1170},
    {1, -3.10f, -3.20f,  37.00f, 0.0f, 1170},
    {1, -0.90f, -3.20f,  37.00f, 0.0f, 1170},
    {1, 21.10f, -5.45f, -56.30f, 0.0f, 1226},
    {1, 23.30f, -5.45f, -56.30f, 0.0f, 1226},
    {1, 21.10f, -4.88f, -56.35f, 0.0f, 1226},
    {1, 23.30f, -4.88f, -56.35f, 0.0f, 1226}
};
static const uint8_t k_neo_props[] = { 24, 25, 26, 27 };    /* skips; the signs and lights show anyway */

/* The other modes' spots. Bases are far apart with two separate routes
 * between them, about as many pads nearer to one as to the other. */
static const Ts2ArenaModes k_dam_modes = {
    1350, {1046, 1358},                             /* east yard; the walkway above the west one */
    {{1063, 1049, 1345, 1052, 1044, 1035}, {1361, 1060, 1062, 1011, 1353, 1027}},
    {1349, 1037, 1361, 1021}, {1050, 1361, 1358, 1352}
};
static const Ts2ArenaModes k_west_modes = {
    1402, {1549, 1565},                             /* mine floor by the ramp; camp, mine floor */
    {{1570, 1571, 1289, 1277, 1563, 1281}, {1388, 1408, 1567, 1395, 1297, 1390}},
    {1263, 1289, 1565, 1272}, {1296, 1277, 1263, 1404}
};
static const Ts2ArenaModes k_notre_modes = {
    1075, {1067, 1023},                             /* tower door; tower, far end of the nave */
    {{1209, 1037, 1062, 1195, 1069, 1058}, {1088, 1018, 1429, 1041, 1025, 1364}},
    {1032, 1218, 1045, 1010}, {1032, 1010, 1217, 1018}
};
static const Ts2ArenaModes k_chicago_modes = {
    1044, {1135, 1535},                             /* bar; north street, first street */
    {{1587, 1145, 1605, 1586, 1206, 1634}, {1499, 1546, 1540, 1533, 1557, 1542}},
    {1492, 1539, 1587, 1472, 1157}, {1586, 1228, 1157, 1308}
};
static const Ts2ArenaModes k_neo_modes = {
    1067, {1039, 1295},                             /* the arcades; the passage, the north road */
    {{1225, 1002, 1028, 1278, 1035, 1282}, {1108, 1142, 1094, 1105, 1091, 1264}},
    {1011, 1127, 1219, 1084, 1278}, {1116, 1041, 1021, 1053}
};

/* Default weapons are the Story level's own (its set names them all). Its
 * tools are not Arcade weapons -- the Temporal Uplink, and Wild West's Gun
 * Powder, a barrel to carry -- so TNT stands in for the powder, and Notre
 * Dame, with four guns, gets the Crossbow as its fifth. NeoTokyo has four
 * too, and a pair of its machineguns is the fifth. Weapon numbers
 * index the table at 0x2CA1D0. */

#define ARENA_LIST(a) a, sizeof a / sizeof a[0]
static const Ts2Arena k_arenas[] = {
    { 17, 0x698, 35, "Siberia Dam", 0x2D109C, 0x2F8DA8, 0x2F8240, 0x2F81D8,
      0xE5, "textures/misc/lvim_dam1d.xbt",
      {1, 15, 9, 11, 26}, 1, /* Silenced Pistol, Soviet S47, Tactical 12-Gauge, Sniper Rifle, Timed Mine */
      32, /* Ice Station's bots */
      ARENA_LIST(k_dam_starts), ARENA_LIST(k_dam_items), .modes = &k_dam_modes },
    { 18, 0x695, 32, NULL, 0x2D103C, 0x3354E0, 0x3345F0, 0x334560,
      0x101, "textures/misc/lvim_western1d.xbt",
      {7, 12, 8, 27, 23}, 2, /* Garrett Revolver, Vintage Rifle, Garrett x2, TNT, Grenade Launcher */
      24, /* the western characters */
      ARENA_LIST(k_west_starts), ARENA_LIST(k_west_items), ARENA_LIST(k_west_gates),
      0x334410, NULL, NULL, NULL,
      1ull << 0 | 1ull << 12 | 1ull << 14 | 1ull << 18 | 1ull << 19 |
      1ull << 22 | 1ull << 23 | 1ull << 35 | 1ull << 37, .modes = &k_west_modes },
    { 0, 0x697, 34, NULL, 0x2D107C, 0x306AB0, 0x306790, 0x306830,
      0xEA, "textures/misc/lvim_notredame1d.xbt",
      {5, 32, 12, 6, 37}, 3, /* Luger Pistol, Shotgun, Vintage Rifle, Luger x2, Crossbow */
      31, /* the hospital's bots: this level's cast is in its list */
      ARENA_LIST(k_notre_starts), ARENA_LIST(k_notre_items), ARENA_LIST(k_notre_gates),
      0x306008, "\\Device\\CdRom0\\data\\story\\l_34_ST.pak",
      "host0:data/story/l_34_ST.pak", "ob/notredame/ndamedoor2.xbr",
      0x3FF | 1ull << 23 | 1ull << 24, .modes = &k_notre_modes },
    { .name = 0x8FE, .level = 20, .entry = 0x2D0FBC, .arcade = 0x331880,
      .stock_items = 0, .stock_starts = 0x33141C,
      .texture = 0xE7, .image = "textures/misc/lvim_gangster1d.xbt",
      .guns = {3, 12, 28, 32, 27}, .story_set = 6, /* Silenced Luger, Vintage Rifle, Tommy Gun, Shotgun, TNT */
      .bots = 27, /* the gangsters */
      .starts = ARENA_LIST(k_chicago_starts), .items = ARENA_LIST(k_chicago_items),
      .gates = ARENA_LIST(k_chicago_gates), .doors = 0x32DD20,
      .rooms = 1ull << 4 | 1ull << 7 | 1ull << 8 | 1ull << 9 | 1ull << 11 | 1ull << 14 |
               1ull << 16 | 1ull << 19 | 1ull << 23 | 1ull << 27 | 1ull << 29 | 1ull << 30 |
               1ull << 31 | 1ull << 32 | 1ull << 34 | 1ull << 39,
      .edges = {{19, -103.0f}},
      .pack = "\\Device\\CdRom0\\data\\story\\l_20_ST.pak",
      .pack_path = "host0:data/story/l_20_ST.pak",
      .props = ARENA_LIST(k_chicago_props), .blocks = ARENA_LIST(k_chicago_blocks),
      .modes = &k_chicago_modes },
    { .name = 0x69A, .level = 38, .entry = 0x2D10DC, .arcade = 0x302590,
      .stock_items = 0x302328, .stock_starts = 0x3023C8,
      .texture = 0xF3, .image = "textures/misc/lvim_neotokyo1d.xbt",
      .guns = {1, 30, 18, 11, 31}, .story_set = 7, /* Silenced Pistol, SBP90, Scifi Handgun, Sniper Rifle, SBP90 x2 */
      .bots = 38,
      .starts = ARENA_LIST(k_neo_starts), .items = ARENA_LIST(k_neo_items),
      .gates = ARENA_LIST(k_neo_gates), .doors = 0x300878, .door_flags = 0x1001,
      .rooms = 0x1FF | 1ull << 9 | 1ull << 10 | 1ull << 11 | 1ull << 13 | 1ull << 15 |
               1ull << 16 | 1ull << 17 | 1ull << 18 | 1ull << 19 | 1ull << 20 | 1ull << 22 |
               1ull << 23 | 1ull << 27,
      .edges = {{9, 37.5f}, {15, -55.0f}},
      .pack = "\\Device\\CdRom0\\data\\story\\l_38_ST.pak",
      .pack_path = "host0:data/story/l_38_ST.pak",
      .props = ARENA_LIST(k_neo_props), .prop_table = 0x2FE480, .prop_stock = 38,
      .modes = &k_neo_modes }
};
enum { ARENAS = sizeof k_arenas / sizeof k_arenas[0] };

static uint32_t ts2_arena_layout[ARENAS], ts2_arena_label[ARENAS], ts2_arena_own[ARENAS];
static uint32_t ts2_arena_list;         /* the stage list being built, 0 otherwise */

/* The game finds some records as a table's address + size * a number it does
 * not check. A record of our own that sits a whole number of records past the
 * table is found the same way. */
static uint32_t ts2_arena_record(uint32_t table, uint32_t size)
{
    uint32_t va = xbox_HeapAlloc(2 * size, 16);
    return va > table ? va + (size - (va - table) % size) % size : 0;
}

/* The selection action (0x941F0) and the picture (0x94230) find a row as
 * 0x2BD588 + 48 * the item's number, and nothing else reads that number. */
static uint32_t ts2_arena_row(const Ts2Arena *a)
{
    uint32_t *own = &ts2_arena_own[a - k_arenas], va;
    if (a->row)
        return ARENA_ROWS + a->row * 0x30;
    if (!*own && (va = ts2_arena_record(ARENA_ROWS, 0x30)) != 0) {
        memcpy(TS2_PTR8(va), TS2_PTR8(ARENA_ROWS + 17 * 0x30), 0x30);
        TS2_MEM32(va) = a->name;
        TS2_MEM32(va + 4) = a->level;
        TS2_MEM32(va + 8) = UINT32_MAX;
        TS2_MEM32(va + 0x1C) = 0;
        *own = va;
    }
    return *own;
}
static uint32_t ts2_arena_texture(const Ts2Arena *a) { return ARENA_TEXTURES + a->texture * 16; }

static uint32_t ts2_arena_masks(const Ts2Arena *a)
{
    return a->modes ? ARENA_ALL_MASK : ARENA_DM_MASK;
}

/* The chosen mode's bit in a local Arcade Custom match that arenas can have,
 * else 0. The menu tests a level against the same field. */
static uint32_t ts2_arena_custom(void)
{
    uint32_t rule = TS2_MEM32(0x35C42C);
    if (TS2_MEM32(0x35C40C) != 5 || rule < 3 || rule > 17 || TS2_MEM32(0x39A798))
        return 0;
    return TS2_MEM32(ARENA_RULES + 0x1C * rule) & ARENA_ALL_MASK;
}

static int ts2_arena_known(const Ts2Arena *a)
{
    uint32_t row = ts2_arena_row(a);
    return row && TS2_MEM32(row) == a->name && TS2_MEM32(row + 4) == a->level &&
           TS2_MEM32(a->entry) == a->arcade && TS2_MEM32(a->arcade) == ARENA_DM_MASK &&
           TS2_MEM32(a->arcade + 0x14) == a->stock_items &&
           TS2_MEM32(a->arcade + 0x24) == a->stock_starts;
}

/* Both rules use mode bit 4. The existing Arcade descriptor supplies the
 * scenery and weather, and the dam's doors. Starts, pickups and, where the
 * arena needs a way closed, doors are replaced on a private copy. */
/* Put the other modes' starts and pickups after the shared ones. A start's
 * third word is 3 and, by a base, its team's bit. */
static void ts2_arena_modes(const Ts2Arena *a, uint32_t va)
{
    const Ts2ArenaModes *m = a->modes;
    uint32_t t, i, at = TS2_MEM32(va + 0x24) + a->start_count * ARENA_START_SIZE, count = 0;
    uint32_t item[ARENA_MODE_ITEMS][8] = {
        { ARENA_BAGTAG_MASK, 1, 0, 5, (uint32_t)-2, 0, m->bag, 0 },
        { ARENA_CTB_MASK, 32, 0, 1, UINT32_MAX, 0, m->base[0], 0 },
        { ARENA_CTB_MASK, 32, 1, 2, UINT32_MAX, 0, m->base[1], 0 }
    };
    for (t = 0; t < 2; ++t)
        for (i = 0; i < ARENA_TEAM_STARTS; ++i, at += ARENA_START_SIZE) {
            uint32_t start[5] = { ARENA_CTB_MASK, m->team[t][i], 3 | 4u << t, 0, 0 };
            memcpy(TS2_PTR8(at), start, sizeof start);
        }
    count = 3;
    for (i = 0; i < ARENA_ZONES + ARENA_SPEEDS; ++i) {
        int zone = i < ARENA_ZONES;
        uint32_t pad = zone ? m->zones[i] : m->speeds[i - ARENA_ZONES];
        uint32_t one[8] = { zone ? ARENA_ZONES_MASK : ARENA_TAG_MASK, zone ? 32 : 128,
                            zone ? 2 : 1, 0, UINT32_MAX, 0, pad, 0 };
        if (pad)
            memcpy(item[count++], one, sizeof one);
    }
    memcpy(TS2_PTR8(TS2_MEM32(va + 0x14) + a->item_count * ARENA_ITEM_SIZE), item, count * sizeof item[0]);
    TS2_MEM32(va + 0x18) += count;
    TS2_MEM32(va + 0x28) += 2 * ARENA_TEAM_STARTS;
}

static int ts2_arena_prepare(uint32_t n)
{
    const Ts2Arena *a = &k_arenas[n];
    uint32_t i, va, starts, items, doors, props, scenery = 0, stock = 0, set, masks = ts2_arena_masks(a);
    FILE *file;
    if (ts2_arena_layout[n])
        return 1;
    if (!ts2_arena_known(a))
        return 0;
    if (a->pack) {                      /* not offered if it could not load */
        file = xbox_guest_fopen(a->pack, "rb");
        if (!file)
            return 0;
        fclose(file);
    }
    if (a->label && !ts2_arena_label[n] && !(ts2_arena_label[n] = ts2_guest_string(a->label)))
        return 0;
    starts = ARENA_DESC_SIZE;
    items = starts + a->start_count * ARENA_START_SIZE;
    if (a->modes)
        items += 2 * ARENA_TEAM_STARTS * ARENA_START_SIZE;
    doors = items + (a->item_count + (a->modes ? ARENA_MODE_ITEMS : 0)) * ARENA_ITEM_SIZE;
    props = doors + a->gate_count * ARENA_DOOR_SIZE;
    if (a->prop_count) {
        scenery = a->prop_table ? a->prop_table : TS2_MEM32(a->arcade + 0xC);
        stock = a->prop_table ? a->prop_stock : TS2_MEM32(a->arcade + 0x10);
    }
    va = xbox_HeapAlloc(props + (stock + a->block_count) * ARENA_PROP_SIZE, 16);
    set = ts2_arena_record(ARENA_SETS, ARENA_SET_SIZE);
    if (!va || !set)
        return 0;
    /* A set: a name's text id (0, as the levels' own have), a count, 15 slots.
     * sub_0008C1C0 (the menu) and sub_000DFC10 (the level) look it up. */
    memset(TS2_PTR8(set), 0, ARENA_SET_SIZE);
    TS2_MEM32(set + 4) = ARENA_GUNS;
    for (i = 0; i < ARENA_GUNS; ++i)
        TS2_MEM32(set + 8 + 4 * i) = a->guns[i];
    memcpy(TS2_PTR8(va), TS2_PTR8(a->arcade), ARENA_DESC_SIZE);
    TS2_MEM32(va) = masks;
    TS2_MEM32(va + 4) = (set - ARENA_SETS) / ARENA_SET_SIZE;
    TS2_MEM32(va + 8) = a->bots;
    TS2_MEM32(va + 0x14) = va + items;
    TS2_MEM32(va + 0x18) = a->item_count;
    TS2_MEM32(va + 0x24) = va + starts;
    TS2_MEM32(va + 0x28) = a->start_count;
    for (i = 0; i < a->start_count; ++i) {
        uint32_t start[5] = { masks & ~ARENA_CTB_MASK, a->starts[i], 3, 0, 0 };
        memcpy(TS2_PTR8(va + starts + i * ARENA_START_SIZE), start, sizeof start);
    }
    for (i = 0; i < a->item_count; ++i) {
        uint32_t item[8] = { masks, a->items[i].type, a->items[i].slot,
                             0, UINT32_MAX, 0, a->items[i].pad, 0 };
        memcpy(TS2_PTR8(va + items + i * ARENA_ITEM_SIZE), item, sizeof item);
    }
    if (a->modes)
        ts2_arena_modes(a, va);
    if (a->gate_count) {
        for (i = 0; i < a->gate_count; ++i) {
            const Ts2ArenaGate *g = &a->gates[i];
            float at[4] = { g->x, g->y, g->z, g->yaw };
            uint32_t door = va + doors + i * ARENA_DOOR_SIZE;
            memcpy(TS2_PTR8(door), TS2_PTR8(a->doors + g->source * ARENA_DOOR_SIZE), ARENA_DOOR_SIZE);
            TS2_MEM32(door) = i;            /* its place in the game's door array */
            TS2_MEM32(door + 4) = 0x4000 | masks; /* 0x4000: placed by position */
            TS2_MEM32(door + 0x14) = g->pad;
            if (a->door_flags) {            /* not opened by coming near, either */
                TS2_MEM32(door + 0x24) = a->door_flags;
                TS2_MEM32(door + 0x40) = TS2_MEM32(door + 0x44) = 0;
            }
            TS2_MEM32(door + 0x24) |= 1;    /* locked */
            TS2_MEM32(door + 0x30) = TS2_MEM32(door + 0x34) = UINT32_MAX; /* no sounds: it never moves */
            memcpy(TS2_PTR8(door + 0x48), at, sizeof at);
        }
        TS2_MEM32(va + 0x1C) = va + doors;
        TS2_MEM32(va + 0x20) = a->gate_count;
    }
    if (a->prop_count) {
        uint32_t table = va + props;
        memcpy(TS2_PTR8(table), TS2_PTR8(scenery), stock * ARENA_PROP_SIZE);
        for (i = 0; i < a->prop_count; ++i)
            TS2_MEM32(table + a->props[i] * ARENA_PROP_SIZE + 4) |= masks;
        for (i = 0; i < a->block_count; ++i) {
            const Ts2ArenaGate *b = &a->blocks[i];
            float at[3] = { b->x, b->y, b->z };
            uint32_t prop = table + (stock + i) * ARENA_PROP_SIZE;
            memcpy(TS2_PTR8(prop), TS2_PTR8(table + b->source * ARENA_PROP_SIZE), ARENA_PROP_SIZE);
            memcpy(TS2_PTR8(prop + 0xC), at, sizeof at);
            memcpy(TS2_PTR8(prop + 0x1C), &b->yaw, 4);
        }
        TS2_MEM32(va + 0xC) = table;
        TS2_MEM32(va + 0x10) = stock + a->block_count;
    }
    ts2_arena_layout[n] = va;
    return 1;
}

/* The list builder looks up every row's level in turn, with its list in edi.
 * An arena with a row of its own is added there, ahead of Wild West's, with
 * the fields 0x94444 gives the game's own rows. */
extern void sub_000F0EC0(void);
static void ts2_arena_add_rows(void)
{
    uint32_t n, list = g_edi;
    ts2_arena_list = 0;
    for (n = 0; n < ARENAS; ++n) {
        const Ts2Arena *a = &k_arenas[n];
        struct recomp_cpu saved;
        uint32_t item, row = ts2_arena_row(a), entry = ts2_arena_texture(a);
        if (a->row || !(ts2_arena_masks(a) & ts2_arena_custom()) || !ts2_arena_prepare(n))
            continue;
        if (TS2_MEM32(entry) & ARENA_MENU_MASK)
            TS2_MEM32(row + 8) = (int32_t)TS2_MEM32(entry + 8) >= 0 ? a->texture : UINT32_MAX;
        saved = g_cpu;
        g_esp -= 16;
        TS2_MEM32(g_esp) = 0;
        TS2_MEM32(g_esp + 4) = list;
        TS2_MEM32(g_esp + 8) = 0x5F;
        TS2_MEM32(g_esp + 12) = 0x100;
        sub_000F0EC0();
        item = g_eax;
        g_cpu = saved;
        if (!item)
            return;
        TS2_MEM32(item + 0x18) = (row - ARENA_ROWS) / 0x30;
        TS2_MEM32(item + 0x1C) = 0x15;
        TS2_MEM32(item + 0x20) = TS2_MEM32(TS2_MEM32(0x335EA8 + 4 * TS2_MEM32(0x3864FC)) + 4 * a->name);
        TS2_MEM32(item + 0x24) = 3;
        TS2_MEM32(item + 0x30) = 0x941F0;
        TS2_MEM32(item + 0x34) = 0x14;
        TS2_MEM32(item + 0x38) = 0x21;
        TS2_MEM32(item + 0x50) = 0x94230;
    }
}

static uint32_t ts2_arena_descriptor(uint32_t original)
{
    uint32_t n;
    if (ts2_arena_list && original == k_arenas[1].arcade)
        ts2_arena_add_rows();
    for (n = 0; n < ARENAS; ++n)
        if (original == k_arenas[n].arcade && (ts2_arena_masks(&k_arenas[n]) & ts2_arena_custom()) && ts2_arena_prepare(n))
            return ts2_arena_layout[n];
    return original;
}

/* A bot with nothing to chase walks to any pad of the level, so the pads
 * beyond a closed way would send it to the gates. Runs after the level's
 * pads and links are read and before the game builds its room lists from
 * them: keep the arena's pads, in their order (they are looked up by ID
 * with a binary search), the links between them and their firing spots. */
static void ts2_arena_pads(void)
{
    static int16_t place[ARENA_MAX_PADS];
    uint32_t n, i, pads, links, out, kept = 0, indoor = 0, same = 0, cross = 0;
    uint32_t spots, flagged, spot_list, spot_count = TS2_MEM32(0x4982C0);
    uint32_t count = TS2_MEM32(0x498360), link_count = TS2_MEM32(0x49835C);
    uint64_t rooms = 0;
    const Ts2Arena *a = NULL;
    for (n = 0; n < ARENAS; ++n)
        if (TS2_MEM32(k_ts2_rando.level) == k_arenas[n].level && ts2_arena_layout[n])
            rooms = (a = &k_arenas[n])->rooms;
    if (!rooms || TS2_MEM32(0x4AD80C) == 4 || !ts2_arena_custom())
        return;
    pads = TS2_MEM32(0x3A2F28);
    links = TS2_MEM32(0x3A2F2C);
    spot_list = TS2_MEM32(0x3A2F30);
    if (count > ARENA_MAX_PADS || link_count > 16384 || spot_count > ARENA_MAX_PADS ||
        !ts2_vr_ok(spot_list, spot_count * 32) ||
        !ts2_vr_ok(pads, count * 32) || !ts2_vr_ok(links, link_count * 20))
        return;
    for (i = 0; i < count; ++i) {
        uint32_t pad = pads + 32 * i, room = TS2_MEM32(pad + 8) & 0xFFFF;
        place[i] = -1;
        float z;
        memcpy(&z, TS2_PTR8(pad + 0x14), 4);
        if (room >= 64 || !(rooms >> room & 1) ||
            (room && room == a->edges[0].room && z < a->edges[0].z) ||
            (room && room == a->edges[1].room && z < a->edges[1].z))
            continue;
        indoor += TS2_MEM32(pad + 4) & 1;
        memmove(TS2_PTR8(pads + 32 * kept), TS2_PTR8(pad), 32);
        place[i] = (int16_t)kept++;
    }
    for (i = out = 0; i < link_count; ++i) {
        uint32_t link = links + 20 * i, to = links + 20 * out;
        uint32_t a = TS2_MEM32(link + 4), b = TS2_MEM32(link + 8);
        if (a >= count || b >= count || place[a] < 0 || place[b] < 0)
            continue;
        memmove(TS2_PTR8(to), TS2_PTR8(link), 20);
        TS2_MEM32(to + 4) = a = (uint32_t)place[a];
        TS2_MEM32(to + 8) = b = (uint32_t)place[b];
        if ((TS2_MEM32(pads + 32 * a + 8) ^ TS2_MEM32(pads + 32 * b + 8)) & 0xFFFF)
            ++cross;
        else
            ++same;
        ++out;
    }
    /* The firing spots, each with the ID of the pad it belongs to. */
    for (i = spots = flagged = 0; i < spot_count; ++i) {
        uint32_t spot = spot_list + 32 * i, id = TS2_MEM32(spot + 8) & 0xFFFF;
        for (n = 0; n < kept && TS2_MEM32(pads + 32 * n) != id; ++n)
            ;
        if (n == kept)
            continue;
        flagged += TS2_MEM32(spot + 4) & 1;
        memmove(TS2_PTR8(spot_list + 32 * spots++), TS2_PTR8(spot), 32);
    }
    TS2_MEM32(0x4982C0) = spots;
    TS2_MEM32(0x3A2F20) = flagged;
    TS2_MEM32(0x498360) = kept;
    TS2_MEM32(0x49835C) = out;
    TS2_MEM32(0x3A2ECC) = indoor;   /* the loader's counts, which size the lists */
    TS2_MEM32(0x3A2ED4) = same;
    TS2_MEM32(0x39B164) = cross;
}

static void ts2_arena_selector(void (*build)(void))
{
    uint32_t n, table = 0, lang = TS2_MEM32(0x3864FC), name[ARENAS], shown[ARENAS];
    int custom = ts2_arena_custom() && lang < 5;
    if (custom)
        table = TS2_MEM32(0x335EA8 + 4 * lang);
    for (n = 0; n < ARENAS; ++n) {
        const Ts2Arena *a = &k_arenas[n];
        uint32_t row = ts2_arena_row(a), entry = ts2_arena_texture(a);
        shown[n] = a->row && custom && (ts2_arena_masks(a) & ts2_arena_custom()) && !TS2_MEM32(row + 0x1C) && ts2_arena_prepare(n) &&
                   ts2_vr_ok(table, 4 * (a->name + 1));
        if (!shown[n])
            continue;
        /* 0x94459 copies the string pointer. The preview callback looks up
         * the texture later, so its index stays live until the next mount. */
        if (TS2_MEM32(entry) & ARENA_MENU_MASK)
            TS2_MEM32(row + 8) = (int32_t)TS2_MEM32(entry + 8) >= 0 ? a->texture : UINT32_MAX;
        name[n] = TS2_MEM32(table + 4 * a->name);
        if (a->label)
            TS2_MEM32(table + 4 * a->name) = ts2_arena_label[n];
        TS2_MEM32(row + 0x1C) = 1;
    }
    ts2_arena_list = custom && ts2_vr_ok(table, 4 * 0x8FF);
    build();
    ts2_arena_list = 0;
    for (n = 0; n < ARENAS; ++n) {
        if (!shown[n])
            continue;
        TS2_MEM32(ts2_arena_row(&k_arenas[n]) + 0x1C) = 0;
        TS2_MEM32(table + 4 * k_arenas[n].name) = name[n];
    }
}

/* Open one of the disc's packs behind the ones the scene has. With names, only
 * those files show, in the name order the game's search needs, and a bit is
 * returned for each one found; without, all of it (returns 1). A pack is
 * opened as the game does it, so its data streams from the disc. The game
 * closes the handle with all other packs on the next scene transition. */
static uint32_t ts2_arena_mount(const char *disc, uint32_t path, const char *const *names,
                                uint32_t count, uint32_t shown)
{
    uint32_t mounts = TS2_MEM32(0x3585D8), rec, dir, entries, i, n, found = 0, bits = 0;
    struct recomp_cpu saved;
    char magic[4];
    FILE *file;

    if (!path || (count && !shown) || !mounts || mounts >= 25)
        return 0;
    file = xbox_guest_fopen(disc, "rb");
    if (!file)
        return 0;
    if (fread(magic, 1, 4, file) != 4 || memcmp(magic, "P8CK", 4)) {
        fclose(file);
        return 0;
    }
    fclose(file);
    saved = g_cpu;
    g_esp -= 16;
    TS2_MEM32(g_esp) = 0;
    TS2_MEM32(g_esp + 4) = path;
    TS2_MEM32(g_esp + 8) = 0;
    TS2_MEM32(g_esp + 12) = 1;
    k_ts2_rando.mount();
    g_cpu = saved;
    if (TS2_MEM32(0x3585D8) != mounts + 1)
        return 0;
    if (!count)
        return 1;
    rec = 0x3585F8 + 32 * mounts;
    dir = TS2_MEM32(rec + 0x18);
    entries = TS2_MEM32(rec + 0x0C);
    TS2_MEM32(rec + 0x18) = TS2_MEM32(rec + 0x0C) = 0;
    if (entries > 20000 || !ts2_vr_ok(dir, 12 * entries))
        return 0;
    for (i = 0; i < entries && found < count; ++i) {
        uint32_t entry = dir + 12 * i, name = TS2_MEM32(entry);
        for (n = 0; n < count; ++n) {
            uint32_t size = (uint32_t)strlen(names[n]) + 1;
            if (bits >> n & 1 || !ts2_vr_ok(name, size) || memcmp(TS2_PTR8(name), names[n], size))
                continue;
            memcpy(TS2_PTR8(shown + 12 * found++), TS2_PTR8(entry), 12);
            bits |= 1u << n;
            break;
        }
    }
    if (found) {
        TS2_MEM32(rec + 0x18) = shown;
        TS2_MEM32(rec + 0x0C) = found;
    }
    return bits;
}

/* Menu 101 has no pictures of the arenas: they come from the Story
 * selector's pack. */
static void ts2_arena_preview(void)
{
    static uint32_t path, shown;
    const char *names[ARENAS];
    uint32_t n, bits;

    for (n = 0; n < ARENAS; ++n) {
        uint32_t entry = ts2_arena_texture(&k_arenas[n]);
        if (!ts2_arena_known(&k_arenas[n]))
            return;
        names[n] = k_arenas[n].image;
        if (TS2_MEM32(entry) & ARENA_MENU_MASK) {
            TS2_MEM32(entry) &= ~ARENA_MENU_MASK;
            TS2_MEM32(ts2_arena_row(&k_arenas[n]) + 8) = UINT32_MAX;
        }
    }
    if (TS2_MEM32(k_ts2_rando.level) != 101 || TS2_MEM32(0x39A798))
        return;
    if (!path)
        path = ts2_guest_string("host0:data/arcade/l_105.pak");
    if (!shown)
        shown = xbox_HeapAlloc(12 * ARENAS, 4);
    bits = ts2_arena_mount("\\Device\\CdRom0\\data\\arcade\\l_105.pak", path, names, ARENAS, shown);
    for (n = 0; n < ARENAS; ++n)
        if (bits >> n & 1)
            TS2_MEM32(ts2_arena_texture(&k_arenas[n])) |= ARENA_MENU_MASK;
}

/* An arena whose doors' model the Arcade pack lacks opens the level's Story
 * pack for that one file. Without it the doors are left out: the ways stand
 * open, and nothing asks for a model that is not there. */
static void ts2_arena_doors(void)
{
    static uint32_t path[ARENAS], shown;
    uint32_t n;
    for (n = 0; n < ARENAS; ++n) {
        const Ts2Arena *a = &k_arenas[n];
        if (!a->door_pack || TS2_MEM32(k_ts2_rando.level) != a->level ||
            TS2_MEM32(0x4AD80C) == 4 || !ts2_arena_custom() || !ts2_arena_prepare(n))
            continue;
        if (!path[n])
            path[n] = ts2_guest_string(a->door_path);
        if (!shown)
            shown = xbox_HeapAlloc(12, 4);
        TS2_MEM32(ts2_arena_layout[n] + 0x20) =
            ts2_arena_mount(a->door_pack, path[n], &a->door_model, 1, shown) ? a->gate_count : 0;
    }
}

/* A level with no Arcade pack: the game has just failed to open it, which it
 * lets pass, as for the packs it only looks for. The Story pack has the rest
 * of what a match needs, but for five pictures of the match's own. */
static void ts2_arena_pack(void)
{
    static const char *const match[] = {
        "textures/misc/blueteam.xbt", "textures/misc/fade_circle_64x64.xbt",
        "textures/misc/greenteam.xbt", "textures/misc/redteam.xbt",
        "textures/misc/yellowteam.xbt"
    };
    static uint32_t path[ARENAS], match_path, shown;
    uint32_t n;
    for (n = 0; n < ARENAS; ++n) {
        const Ts2Arena *a = &k_arenas[n];
        if (!a->pack || TS2_MEM32(k_ts2_rando.level) != a->level ||
            TS2_MEM32(0x4AD80C) == 4 || !ts2_arena_custom() || !ts2_arena_prepare(n))
            continue;
        if (!path[n])
            path[n] = ts2_guest_string(a->pack_path);
        if (!match_path)
            match_path = ts2_guest_string("host0:data/arcade/l_100.pak");
        if (!shown)
            shown = xbox_HeapAlloc(12 * 5, 4);
        ts2_arena_mount(a->pack, path[n], NULL, 0, 0);
        ts2_arena_mount("\\Device\\CdRom0\\data\\arcade\\l_100.pak", match_path, match, 5, shown);
    }
}
