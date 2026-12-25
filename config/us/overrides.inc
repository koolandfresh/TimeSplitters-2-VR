/*
 * TimeSplitters 2, USA release: where the overrides in src/recomp_manual.c
 * attach. Certificate region 0x1, version 2, built 2002-10-01, default.xbe
 * SHA-1 3ec95fe3ae9e7794d83a5b489ad8583f352e0c18. Every sub_XXXXXXXX here is
 * an address in that exact XBE.
 *
 * src/recomp_manual.c includes this, after the hooks it calls, when
 * src/recomp/ts2_region.h says the USA release was lifted, and
 * scripts/build.py gives the lifter the two together (see the end of
 * recomp_manual.c). The reasons for each override are beside its hook there.
 *
 * Each address was found in the USA XBE by what the PAL function does, not
 * by one shift: the USA code is the PAL code moved by a different amount in
 * each stretch of .text (none around 0x22000, -0x30 at the camera, -0x40 to
 * -0x70 through the front end and the HUD, -0x430 from the handheld's map
 * to the menu panels, -0x450 to -0x410 among the drawing functions, -0x430
 * again from the batch on), so each was checked where it is. How is beside
 * it; "PAL 0x..." is the address in config/pal/overrides.inc.
 */

/* camera_setup is sub_00032D90 (PAL 0x00032DC0). It turns its third
 * argument into aspect * width / height, builds the projection with
 * sub_000E6A00 (PAL 0x000E6E30: build_projection, whose other callers are
 * the front end's cameras), and stores tan(fov/2) at camera+0x31C and
 * aspect * tan(fov/2) at camera+0x320 -- the description in recomp_manual.c,
 * instruction for instruction. */
extern void sub_00032D90_gen(void);
void sub_00032D90(void) { ts2_camera_setup(sub_00032D90_gen); }

/* camera_draw is sub_00033220 (called by the level's frame at 0x000223E4
 * for each camera): a camera's view drawn and, for one with +0x21C bit 8,
 * copied from the top-left 256x256 of the screen into its texture at the
 * end (sub_001B7CA0): in VR that pass is kept as drawn (ts2_camera_draw). */
extern void sub_00033220_gen(void);
void sub_00033220(void) { ts2_camera_draw(sub_00033220_gen); }

/* VR research (RECOMP_TS2_VR_REMOTE_TEST): the script call that shows a
 * camera's view on the HUD, sub_00036F70(descriptor, seconds), and the
 * steam valves' first descriptor (Siberia, 0x00172B1A). */
extern void sub_00036F70(void);
void (*const k_ts2_remote_view)(void) = sub_00036F70;
const uint32_t k_ts2_remote_desc = 0x002F8B28;
/* A camera view turned by the pointer (recomp_manual.c, ts2_vr_cam_point):
 * the level script's op that has the player look through a camera
 * (sub_00030640: (context, id); player state 8, the camera object at the
 * character's +0x124 +0x1444), for its PC test, and the script's (id,
 * record) pairs it looks the camera up in (sub_000DF1E0: 0x4A4620, 8 bytes
 * each, [0x3869D0] of them). */
extern void sub_00030640(void);
const Ts2CamView k_ts2_cam_view = { sub_00030640, 0x004A4620, 0x003869D0 };
/* The Story randomizer (recomp_manual.c, ts2_rando_*; docs/vr/ts2-game-hooks.md
 * section 10): the level table (0x20 each: +4 the level, +0x10 the story
 * descriptor), the level number's global, the mode's (4 Story), the weapon
 * sets (0x44 each) and the character lists (0x7C each). Level load,
 * sub_000DD430 (called once at each level start from the level's loop
 * sub_00168E60, at 0x00168ECE; it loads the set's guns at 0x000DD51C and the
 * list's characters at 0x000DD526), is wrapped: the records are changed
 * before it. */
/* And its WEAPON SET: the Arcade's named sets, the nine from set 14 (Assorted,
 * Plasma, Conventional, Explosives, Firestarter, Retro, Neon, Rockets,
 * MapMaker; +0 each one's name text id); one more pak opened, sub_00085D50(path,
 * 0, 1), with the paths' text at 0x221EB0 (host0:data/gun.pak) and 0x221F00
 * (host0:data/sounds.pak), as the mounts at a level's start, sub_00086560
 * (wrapped: a story level there opens only its own pak), open them for
 * Arcade. */
extern void sub_00085D50(void);
/* The player's custom weapon sets: the profiles' records at [0x493144], 0x20D8
 * each, the one in use [0x3F4E90] (sub_00195AE0 gives its Arcade block,
 * +0xE0); five sets of 0x44 from the block's +0xF8 (sub_0008C1C0: set index 10
 * and up; made blank, every place -1, by sub_00090270). */
const Ts2Rando k_ts2_rando = { 0x002D0F48, 0x004A46EC, 0x004AD80C, 0x002CF858, 0x002CE4E0,
                               0x002CF858 + 0x44 * 14, sub_00085D50, 0x00221EB0, 0x00221F00,
                               0x00221E9C,      /* host0:data/chr.pak: ENEMIES ANY LEVEL */
                               0x00493144, 0x003F4E90, 0x20D8, 0xE0 + 0xF8, 5 };
/* Its SUPPLIES and MUSIC: the Story music rows at 0x3441C0, 0x34 a
 * level-table index (read only by sub_001AAAF0, which opens the level's
 * thirteen tracks at its start from sub_000DD6F0 / sub_000DD570, after
 * sub_000DD430, and sub_001BA250, a slot's volume); the ammo amount table at
 * 0x2D0340 (70 rows of 0x18, resolved for the difficulty when the level's
 * items are made, sub_000E1D80 -> sub_000E0750 -> sub_0013FA30); the armour
 * shares at 0x2D7950 (read by sub_0013D770 when armour is picked up). */
const Ts2RandoSupplies k_ts2_rando_supplies = { 0x003441C0, 0x002D0340, 0x002D7950 };
extern void sub_000DD430_gen(void);
void sub_000DD430(void) { ts2_rando_level_load(sub_000DD430_gen); }
#include "../../src/ts2_arenas.h"

extern void sub_00086560_gen(void);
void sub_00086560(void)
{
    ts2_rando_mounts(sub_00086560_gen);
    ts2_arena_preview();
    ts2_arena_pack();
    ts2_arena_doors();
}

/* Arcade Custom's stage selector and the Arcade descriptor lookup.
 * The Story lookup (0xDEAB0) and the stock selection action (0x941F0)
 * stay native. Keep the wrappers here so the lifter sees both originals. */
extern void sub_00094360_gen(void);
void sub_00094360(void) { ts2_arena_selector(sub_00094360_gen); }
extern void sub_000DEA80_gen(void);
void sub_000DEA80(void)
{
    sub_000DEA80_gen();
    g_eax = ts2_arena_descriptor(g_eax);
}
/* A level's bot pads and links, read from its levelNN.raw (called only by
 * sub_00130B30, which then builds the room lists): counts 0x498360 and
 * 0x49835C, arrays [0x3A2F28] (32 bytes each) and [0x3A2F2C] (20 each). */
extern void sub_0012FF30_gen(void);
void sub_0012FF30(void)
{
    sub_0012FF30_gen();
    ts2_arena_pads();
}

/* The cheats (docs/vr/ts2-game-hooks.md, "Cheats"): the 13 at 0x2BDC18, in
 * force when switched on (0x4AD690, bit n for entry n), allowed in this
 * game (0x4AD694) and unlocked: sub_000A9900, a bit for each the profile's
 * challenges have unlocked (sub_001AE9D0), is wrapped to add those the VR
 * menu's CHEATS page switches on. */
const Ts2Cheats k_ts2_cheats = { 0x004AD690, 0x004AD694 };
/* A network game is up (System Link): 1 from sub_00123670 (the network
 * driver's start; sub_00127560 installs the driver when the System Link
 * screen is chosen) until sub_00126A80 shuts it down, 0 otherwise. While
 * it is 1 the GAMEPLAY rows, the cheats and limb loss are as the game is,
 * and the VR menu does not hold the game (ts2_play_note). Seen on the PC:
 * 1 as a host's lobby opens and as a joiner picks Join Game, through the
 * lobby and the match, and 0 again when the host cancels its lobby. */
const Ts2Net k_ts2_net = { 0x0039A798 };
/* Every character's arms record, by slot: the table's pointer at
 * 0x00356668, 0x1580 bytes a slot, 90 slots (the radar sub_000BF8F0 walks
 * it; +4 the character's id, +0x13D0 the character, 0 for a free slot).
 * Read by the drone log (RECOMP_TS2_DRONE_LOG, research). */
const uint32_t k_ts2_arms_pool[3] = { 0x00356668u, 0x1580u, 90u };
extern void sub_000A9900_gen(void);
void sub_000A9900(void) { ts2_cheats_unlocked(sub_000A9900_gen); }

/* The OPTIONS page (docs/vr/ts2-game-hooks.md, "Options"): the Audio/Video
 * settings' globals (music on, sound on, music volume, sound volume,
 * subtitles, HUD border) and their copies in the profile (its game block,
 * +0xE0: +0xDC, +0xE0, +0xE4, +0xE8, +0xF0, +0xF4; loaded by sub_0008E340
 * and sub_0008F1E0, stored by sub_0009FD20); the profiles ([0x493144],
 * 0x20D8 each, player n's [0x3F4E90 + 4n], as sub_00195540 reads it) and
 * their control blocks (+0x20, 0xC0 bytes: [player+0x14] in a level, set at
 * 0x00143289); the front end's player records (0x4AE680, 0x7AC each, as
 * sub_00087060 picks one) and their copies of the block (+0x59C, copied by
 * sub_00096FE0 and back by sub_000A0C80); the music's volume set by
 * sub_001BA400. The game's menu items, sub_000F0EC0, left out in VR where
 * made (its return addresses): Options > Audio/Video Options (0x00096044),
 * Player Options > Controls and Preferences (0x00097C2E, 0x00097C73; their
 * handlers sub_000975C0 and sub_00097620), the pause menu's Controls and
 * Preferences (0x000D7143, 0x000D71F0). */
extern void sub_001BA400(void);
const Ts2Options k_ts2_options = {
    { 0x002BB85C, 0x002BB860, 0x002BB864, 0x002BB868, 0x0035F0AC, 0x0035F0B0 },
    { 0xE0 + 0xDC, 0xE0 + 0xE0, 0xE0 + 0xE4, 0xE0 + 0xE8, 0xE0 + 0xF0, 0xE0 + 0xF4 },
    0x00493144, 0x003F4E90, 0x20D8, 0x20, 0x004AE680, 0x7AC, 0x59C, sub_001BA400,
    { 0x00096044, 0x00097C2E, 0x00097C73, 0x000D7143, 0x000D71F0 },
    0x002CCAA8, 0x3B0, 0x3B4
};
extern void sub_000F0EC0_gen(void);
void sub_000F0EC0(void) { ts2_options_item(sub_000F0EC0_gen); }
/* The pause menu's OPTIONS page, sub_000D6FB0 (reached through the game's
 * table of functions): its slabs' places, from the tables at 0x2CCAA8 (the
 * tops; the bottoms at 0x2CCB50, the items' +0x58 at 0x2CCBF8), [slots][slot]
 * as it indexes them, and its slabs from window + 0x3B0, 0x3B4 apart. The
 * items left after Controls and Preferences are taken out are centred on
 * its row and spaced evenly (ts2_options_pause, ts2_options_restack). */
extern void sub_000D6FB0_gen(void);
void sub_000D6FB0(void) { ts2_options_pause(sub_000D6FB0_gen); }
/* The pause menu's ring of health and armour arcs, sub_000D1DD0: called by
 * every one of its pages (sub_000D27F0, sub_000D3C20 and eleven more, all in
 * 0x000D27F0-0x000D92D0) each frame it is shown, and by nothing else. VR
 * takes it as the sign that the menu is up (ts2_pause_ring), for a network
 * game, where the menu does not pause the game. */
extern void sub_000D1DD0_gen(void);
void sub_000D1DD0(void) { ts2_pause_ring(sub_000D1DD0_gen); }
/* The menus' layout, sub_000F1160 (its one argument the window): each
 * slab's middle and each item's place worked out from the slabs' tops and
 * bottoms, once. The pause page's builder calls it last (0x000D7438), so
 * the items left are moved here, before it runs (ts2_options_layout); moved
 * after the builder returned they stayed where they were. */
extern void sub_000F1160_gen(void);
void sub_000F1160(void) { ts2_options_layout(sub_000F1160_gen); }

/* Steps move you (src/recomp_manual.c, ts2_vr_walk): the walk step
 * sub_00144EB0, the head's step added to player 1's where the player update
 * calls it in the normal movement state (returning to 0x00147047). */
extern void sub_00144EB0_gen(void);
void sub_00144EB0(void) { ts2_vr_walk(sub_00144EB0_gen, 0x00147047); }

/* The MapMaker randomizer (docs/vr/ts2-game-hooks.md, section 11): MapMaker's
 * tile catalogue, 30 records of 0x98 at 0x3476C8 (its memory meter reads
 * their costs, sub_00114FB0), and the XBE's mapmakersave section at
 * 0x4C6D00, the image every map save carries (4096 bytes). */
/* Map names from the game's text (english ids): character names 67-222,
 * story items 54-64, the arcade's places 1678-1700, story levels 2461-2469
 * (Chicago to Space Station); place words looked for in strings 0-3999.
 * MapMaker's music list: 49 track ids at 0x2D3010 (sub_0011A5F0). The tile
 * types' doorway pads: 30 pointers at 0x347650, read where a level's pads
 * load (sub_0012E440) and the tiles are tied for the bots (sub_00130720). */
const Ts2MapGen k_ts2_mapgen = { 0x003476C8, 0x004C6D00, { 67, 222 }, { 54, 64 }, { 1678, 1700 },
                                 { 2461, 2469 }, 4000, 0x002D3010, 0x00347650 };

/* MapMaker's memory meter, a map read from a save and the level built from
 * it (src/ts2_mapsize.h). */
extern void sub_00114FB0_gen(void);
void sub_00114FB0(void) { ts2_map_meter(sub_00114FB0_gen); }
extern void sub_00114E80_gen(void);
void sub_00114E80(void) { ts2_map_cost(sub_00114E80_gen); }
extern void sub_0011F6B0_gen(void);
void sub_0011F6B0(void) { ts2_map_read(sub_0011F6B0_gen); }
extern void sub_000E1D80_gen(void);
void sub_000E1D80(void) { ts2_map_built(sub_000E1D80_gen); }

/* front_end_scene is sub_0009F180 (PAL 0x0009F1C0): it builds its camera
 * through sub_00095CA0 (PAL 0x00095CE0), which calls build_projection. */
extern void sub_0009F180_gen(void);
void sub_0009F180(void) { ts2_front_end_scene(sub_0009F180_gen); }

/* present is sub_001CC100 (PAL 0x001CC530): the only function in the game's
 * code that calls D3DDevice_Swap. */
extern void sub_001CC100_gen(void);
void sub_001CC100(void) { ts2_present(sub_001CC100_gen); }

/* reserve is sub_001C8E35 (PAL 0x001C9265): 52 callers, a switch on its
 * first argument (the primitive type), and it calls the flush. flush is
 * sub_001C98AF (PAL 0x001C9CDF): it draws through sub_001CC1D0, the game's
 * only call of D3DDevice_DrawVertices, and sub_001CC150 (DrawIndexedVertices);
 * sub_001C924C (PAL 0x001C967C) is the other way that calls the draw. */
extern void sub_001C98AF(void);
extern void sub_001C8E35_gen(void);
void sub_001C8E35(void) { ts2_ui_reserve(sub_001C8E35_gen, sub_001C98AF); }
extern void sub_001C98AF_gen(void);
void sub_001C98AF(void) { ts2_ui_batch_flush(sub_001C98AF_gen); }

/* The engine's shared drawing functions, whose callers are the sites. Each is
 * the PAL one at the shift of its stretch of code: a function start there
 * that reaches reserve through its calls (the text ones, through a jmp), in
 * the same order and spacing as the PAL ones. The sites below call 18 of
 * them; sub_001B7110 is called through the thunk at 001B7430 (jmp), as in
 * PAL, so its sites are the callers of the thunk. */
extern void sub_001B5E80_gen(void);   /* PAL 0x001B6290, -0x410 */
void sub_001B5E80(void) { ts2_ui_enter(); sub_001B5E80_gen(); ts2_ui_leave(); }
extern void sub_001B6210_gen(void);   /* PAL 0x001B6620, -0x410 */
void sub_001B6210(void) { ts2_ui_enter(); sub_001B6210_gen(); ts2_ui_leave(); }
extern void sub_001C0F18_gen(void);   /* PAL 0x001C1328, -0x410 */
void sub_001C0F18(void) { ts2_vr_lock_mark_tint(0xC, 0); ts2_ui_enter(); sub_001C0F18_gen(); ts2_ui_leave(); }
extern void sub_001B5A70_gen(void);   /* PAL 0x001B5E80, -0x410 */
void sub_001B5A70(void) { ts2_ui_enter(); sub_001B5A70_gen(); ts2_ui_leave(); }
extern void sub_001B54D0_gen(void);   /* PAL 0x001B58E0, -0x410 */
void sub_001B54D0(void) { ts2_ui_enter(); sub_001B54D0_gen(); ts2_ui_leave(); }
extern void sub_001B6610_gen(void);   /* PAL 0x001B6A20, -0x410 */
void sub_001B6610(void) { ts2_ui_enter(); sub_001B6610_gen(); ts2_ui_leave(); }
extern void sub_001B75F0_gen(void);   /* PAL 0x001B7A00, -0x410 */
void sub_001B75F0(void) { ts2_ui_enter(); sub_001B75F0_gen(); ts2_ui_leave(); }
extern void sub_001B52C0_gen(void);   /* PAL 0x001B56D0, -0x410 */
void sub_001B52C0(void) { ts2_ui_enter(); sub_001B52C0_gen(); ts2_ui_leave(); }
extern void sub_00058300_gen(void);   /* PAL 0x00058360, -0x60 */
void sub_00058300(void) { ts2_ui_enter(); sub_00058300_gen(); ts2_ui_leave(); }
extern void sub_001B5990_gen(void);   /* PAL 0x001B5DA0, -0x410 */
void sub_001B5990(void) { ts2_ui_enter(); sub_001B5990_gen(); ts2_ui_leave(); }
extern void sub_001B3AC0_gen(void);   /* PAL 0x001B3ED0, -0x410 */
void sub_001B3AC0(void) { ts2_ui_enter(); sub_001B3AC0_gen(); ts2_ui_leave(); }
extern void sub_000C4F10_gen(void);   /* PAL 0x000C4F80, -0x70 */
void sub_000C4F10(void) { ts2_ui_enter(); sub_000C4F10_gen(); ts2_ui_leave(); }
extern void sub_001B75A0_gen(void);   /* PAL 0x001B79B0, -0x410 */
void sub_001B75A0(void) { ts2_vr_lock_mark_tint(0x24, 1); ts2_ui_enter(); ts2_pad_buttons_upright(); sub_001B75A0_gen(); ts2_ui_leave(); }
/* The pause menu's face buttons from the buttons atlas (ts2_pad_buttons_upright):
 * sub_000AA360(x0, y0, x1, y1, button, alpha) binds the atlas ([0x2BF44C]),
 * picks the button's texels (button 0 B, 1 A, 2 Y, 3 X, from the top row;
 * 4 START, 5 BACK, from the row below; its jump table at 0x000AA428) and
 * calls sub_001B75A0, which returns to 0x000AA421. Its callers are the
 * pause menu's pages, through sub_000CCEC0 and sub_000CD030 (the prompt and
 * its label). */
const uint32_t k_ts2_pad_atlas_site = 0x000AA421;
extern void sub_001B7450_gen(void);   /* PAL 0x001B7860, -0x410 */
void sub_001B7450(void) { ts2_ui_enter(); sub_001B7450_gen(); ts2_ui_leave(); }
extern void sub_001B7540_gen(void);   /* PAL 0x001B7950, -0x410 */
void sub_001B7540(void) { ts2_ui_enter(); sub_001B7540_gen(); ts2_ui_leave(); }
extern void sub_000AA5B0_gen(void);   /* PAL 0x000AA5F0, -0x40 */
void sub_000AA5B0(void) { ts2_ui_enter(); sub_000AA5B0_gen(); ts2_ui_leave(); }
extern void sub_000AABB0_gen(void);   /* PAL 0x000AABF0, -0x40 */
void sub_000AABB0(void) { ts2_ui_enter(); sub_000AABB0_gen(); ts2_ui_leave(); }
extern void sub_000AA630_gen(void);   /* PAL 0x000AA670, -0x40 */
void sub_000AA630(void) { ts2_ui_enter(); sub_000AA630_gen(); ts2_ui_leave(); }
extern void sub_00138BA0_gen(void);   /* PAL 0x00138FE0, -0x440 */
void sub_00138BA0(void) { ts2_ui_enter(); sub_00138BA0_gen(); ts2_ui_leave(); }
extern void sub_001AB380_gen(void);   /* PAL 0x001AB7C0, -0x440 */
void sub_001AB380(void) { ts2_ui_enter(); sub_001AB380_gen(); ts2_ui_leave(); }
extern void sub_001AC350_gen(void);   /* PAL 0x001AC790, -0x440 */
void sub_001AC350(void) { ts2_ui_enter(); sub_001AC350_gen(); ts2_ui_leave(); }
extern void sub_001AC910_gen(void);   /* PAL 0x001ACD50, -0x440 */
void sub_001AC910(void) { ts2_ui_enter(); sub_001AC910_gen(); ts2_ui_leave(); }
extern void sub_001AC990_gen(void);   /* PAL 0x001ACDD0, -0x440 */
void sub_001AC990(void) { ts2_ui_enter(); sub_001AC990_gen(); ts2_ui_leave(); }
extern void sub_001AC9F0_gen(void);   /* PAL 0x001ACE30, -0x440 */
void sub_001AC9F0(void) { ts2_ui_enter(); sub_001AC9F0_gen(); ts2_ui_leave(); }
extern void sub_001ACA50_gen(void);   /* PAL 0x001ACE90, -0x440 */
void sub_001ACA50(void) { ts2_ui_enter(); sub_001ACA50_gen(); ts2_ui_leave(); }
extern void sub_001ACD10_gen(void);   /* PAL 0x001AD150, -0x440 */
void sub_001ACD10(void) { ts2_ui_enter(); sub_001ACD10_gen(); ts2_ui_leave(); }
extern void sub_001ACD90_gen(void);   /* PAL 0x001AD1D0, -0x440 */
void sub_001ACD90(void) { ts2_ui_enter(); sub_001ACD90_gen(); ts2_ui_leave(); }
/* The quad drawer: also where the menus' header draws the small title
 * logo, returning to 0x000897D6, left out while only its VR lettering would
 * show (ts2_ui_logo_quad). */
const uint32_t k_ts2_menu_logo_site = 0x000897D6u;
extern void sub_001B7110_gen(void);   /* PAL 0x001B7520, -0x410 */
void sub_001B7110(void) { ts2_ui_logo_quad(sub_001B7110_gen); }

/* Where TimeSplitters 2 (USA, this XBE) draws what: the PAL table with each
 * site moved to the USA return address of the same call -- the shift of its
 * stretch of code, checked on every entry to follow a call to one of the
 * functions wrapped above. Ends at site 0. */
const Ts2UiPlace k_ts2_ui_places[] = {
    /* Full-screen quads, fades and post passes (the glow over the frame). */
    { 0x000224CA, TS2_UI_STRETCH }, { 0x000224F3, TS2_UI_STRETCH },
    { 0x00022520, TS2_UI_STRETCH }, { 0x00022548, TS2_UI_STRETCH },
    { 0x00022635, TS2_UI_STRETCH }, { 0x00022650, TS2_UI_STRETCH },
    { 0x0002266B, TS2_UI_STRETCH }, { 0x0002268A, TS2_UI_STRETCH },
    { 0x000C9FCA, TS2_UI_STRETCH }, { 0x000CA261, TS2_UI_STRETCH },
    { 0x000CA4CA, TS2_UI_STRETCH },
    /* Backdrop: the tunnel ring, the title screen's nebula, the footer. */
    { 0x00088783, TS2_UI_STRETCH }, { 0x000B8559, TS2_UI_STRETCH },
    { 0x000898AF, TS2_UI_STRETCH },
    /* Header banner and the rules under and below it. */
    { 0x000896B4, TS2_UI_STRETCH }, { 0x0008974E, TS2_UI_STRETCH },
    { 0x000897FF, TS2_UI_STRETCH }, { 0x0008982A, TS2_UI_STRETCH },
    { 0x00089852, TS2_UI_STRETCH }, { 0x000898D7, TS2_UI_STRETCH },
    /* Left edge: the scrolling binary, the logo and the screen's name
     * beneath it, the button hints. */
    { 0x00088565, TS2_UI_LEFT }, { 0x000885BD, TS2_UI_LEFT },
    { 0x000897D6, TS2_UI_LEFT }, { 0x00089965, TS2_UI_LEFT },
    { 0x000EFFE5, TS2_UI_LEFT },
    /* Right edge: the purple glow. */
    { 0x00088972, TS2_UI_RIGHT },
    /* Kept in proportion: panels, their glow and selection bar, menu
     * items, the title logo, the level name, the loading picture. The glow
     * (000EF3F4) is the panel's shadow as well as its rays, so it stays
     * with the panel; on the story screens, where the panel is at the
     * right, its rays end at the old edge. */
    { 0x000EF3F4, TS2_UI_CENTRE }, { 0x000EF00A, TS2_UI_CENTRE },
    { 0x000EEB67, TS2_UI_CENTRE }, { 0x000EFCD6, TS2_UI_CENTRE },
    { 0x000EE359, TS2_UI_CENTRE }, { 0x000EE3D4, TS2_UI_CENTRE },
    { 0x000EE3B8, TS2_UI_CENTRE }, { 0x000EE398, TS2_UI_CENTRE },
    { 0x000EE374, TS2_UI_CENTRE }, { 0x000EE61D, TS2_UI_CENTRE },
    { 0x000F155A, TS2_UI_CENTRE }, { 0x000F15E6, TS2_UI_CENTRE },
    { 0x00088F73, TS2_UI_CENTRE }, { 0x0008905B, TS2_UI_CENTRE },
    { 0x000EFA27, TS2_UI_CENTRE }, { 0x00089CF5, TS2_UI_CENTRE },
    { 0x001A1CEB, TS2_UI_CENTRE }, { 0x000895A6, TS2_UI_CENTRE },

    /* Arcade screens: the hex backdrop, the level list's pictures, the
     * character select (portraits, name, stats, the picture of the one
     * chosen), the panel's corners and scroll arrow, and the row of
     * player figures at the bottom right, opposite the button hints. */
    { 0x000A5045, TS2_UI_STRETCH },
    { 0x0008A3A2, TS2_UI_CENTRE }, { 0x0008F7F7, TS2_UI_CENTRE },
    { 0x0008F975, TS2_UI_CENTRE }, { 0x0008F9E6, TS2_UI_CENTRE },
    { 0x0008FBE3, TS2_UI_CENTRE }, { 0x001B706A, TS2_UI_CENTRE },
    { 0x001B70B3, TS2_UI_CENTRE }, { 0x001B70EF, TS2_UI_CENTRE },
    { 0x000EE3FA, TS2_UI_CENTRE }, { 0x000EE416, TS2_UI_CENTRE },
    { 0x000F022F, TS2_UI_CENTRE },
    { 0x0008E94D, TS2_UI_RIGHT },

    /* In-game HUD, from an Arcade match: the rank badge in the top left
     * corner, the radar in the top right, each hand's ammo at its own
     * bottom corner (one piece of code draws both, hence SIDE), the kill
     * message and the crosshair in the middle. The health and armour arcs
     * are one ellipse framing the view, so it spans the picture. */
    { 0x000BCECE, TS2_UI_LEFT },   { 0x000BCF3E, TS2_UI_LEFT },
    { 0x000BD0B9, TS2_UI_LEFT },
    { 0x000BFD4E, TS2_UI_RIGHT },  { 0x000BFF64, TS2_UI_RIGHT },
    { 0x000BFFC3, TS2_UI_RIGHT },  { 0x000C0204, TS2_UI_RIGHT },
    { 0x000C02B4, TS2_UI_RIGHT },  { 0x000C03CF, TS2_UI_RIGHT },
    { 0x000BE5FC, TS2_UI_SIDE },   { 0x000BEDE7, TS2_UI_SIDE },
    /* The dark backing drawn under each ammo number, from its own call
     * site: left to the width guess it stayed in the 4:3 layout, beside
     * the bars, while the number went to the corner. */
    { 0x000BE5CF, TS2_UI_SIDE },
    { 0x000BC2AC, TS2_UI_CENTRE }, { 0x00058610, TS2_UI_CENTRE },
    { 0x000C92DF, TS2_UI_STRETCH },
    /* Sprites the game places in the world and projects to the screen
     * itself (the brazier's flame, muzzle flashes): they were projected
     * through the widened camera, so they are already where the 3D is and
     * squeezing them would pull them off it. */
    { 0x001BFE0F, TS2_UI_STRETCH }, { 0x001BE7AE, TS2_UI_STRETCH },
    { 0x001BE7E4, TS2_UI_STRETCH }, { 0x001BE947, TS2_UI_STRETCH },
    /* The handheld's map. It is drawn at the start of the frame into a
     * corner of the back buffer (x 128 on, scissored to 128..309 by
     * 0..181), copied out of it with CopyRects into the 128x128 texture the
     * handheld's screen shows, and the screen is then cleared for the
     * level. Whatever is drawn there has to stay at its own pixels, or
     * widescreen's squeeze moves it out of the corner that is copied. */
    { 0x000E6146, TS2_UI_STRETCH }, { 0x000E4C4E, TS2_UI_STRETCH },
    { 0x000E50E7, TS2_UI_STRETCH }, { 0x000E51B5, TS2_UI_STRETCH },
    { 0x000E4458, TS2_UI_STRETCH }, { 0x000E44E1, TS2_UI_STRETCH },
    { 0x000E53C5, TS2_UI_STRETCH }, { 0x000E63EC, TS2_UI_STRETCH },
    /* A monitor's "no signal" static, the same way: sub_00034A30 draws it
     * into the top-left 256x256 and copies it out (0x00034B17). */
    { 0x00034ADE, TS2_UI_STRETCH }, { 0x00034B04, TS2_UI_STRETCH },
    /* Pause menu (in-game Start): the ring of health and armour arcs
     * (sub_000D1DD0, every page, through the same arc helper as the HUD's
     * 000C92DF) and the dark cap across its top. Left to the width guess,
     * a piece of the ring the engine's batch cut off at less than 75% of
     * the width -- the cut point moves frame to frame as the batch fills --
     * was squeezed for that frame, and the arc flickered inward. */
    { 0x000D1E8F, TS2_UI_STRETCH },
    { 0x000CDA90, TS2_UI_STRETCH }, { 0x000CDAB6, TS2_UI_STRETCH },
    /* Its backing: the dim, letterbox bars and rules, the blue backdrop.
     * Always full width, so the guess got them right; set so they stay
     * right under RECOMP_WIDESCREEN_2D=centre too. */
    { 0x000CCB1F, TS2_UI_STRETCH }, { 0x000CCB43, TS2_UI_STRETCH },
    { 0x000CCB67, TS2_UI_STRETCH }, { 0x000CCB95, TS2_UI_STRETCH },
    { 0x000CCBC0, TS2_UI_STRETCH }, { 0x000CCA8E, TS2_UI_STRETCH },
    { 0, TS2_UI_AUTO }
};

/* Extra characters from mods: the roster and its screens have not been
 * found in this release yet, so a mod's characters.ini is reported and left
 * alone (roster 0). PAL's are in config/pal/overrides.inc. */
const Ts2Roster k_ts2_roster = { 0 };

/* Loose mod files inside the paks: the pak table and its readers have not
 * been found in this release yet (table 0), so files/ and paks/ in a mod are
 * not served; whole data/*.pak files in a mod still are (the toolkit's
 * RECOMP_MODS). PAL's are in config/pal/overrides.inc. */
const Ts2Paks k_ts2_paks = { 0 };

/* VR (src/recomp_manual.c, "TimeSplitters 2 in VR"): 2D not drawn at all in
 * VR, PAL 0x00058670 and the four world-sprite sites at their USA shifts. The first is the crosshair, the one CENTRE site of the in-game
 * HUD outside the HUD's own code (its neighbour in the table, in that code,
 * is taken to be the kill message): to be confirmed in the headset. The
 * rest are the sprites the game projects to the screen itself (flames,
 * muzzle flashes), which in stereo would lie flat on the view until they
 * are drawn again for each eye. */
const uint32_t k_ts2_vr_hidden[] = {
    0x00058610, 0x001BFE0F, 0x001BE7AE, 0x001BE7E4, 0x001BE947,
    0
};

/* VR: the game's aim reticle, not drawn (ts2_vr_hidden). draw_crosshair,
 * sub_000C83B0, called by the in-level draw at 0x000DE8A3 in first person,
 * draws it at 0x000C87EC while the aim mode (player+0x884) is on, its
 * picture by the weapon's HUD type. Its other draw, 0x000C89C6, is weapon
 * 14's lock-on reticle, the Homing Launcher's: not drawn either. It is
 * placed where the game's own aim falls on the flat picture, which in VR is
 * not where the hand points. Only the draw is skipped: the lock-on itself is
 * untouched. */
const uint32_t k_ts2_vr_reticle[] = {
    0x000C87EC, 0x000C89C6,
    0
};

/* VR: HUD the table spans across the picture (STRETCH), shown on the HUD
 * panel instead: the health and armour arcs. */
const uint32_t k_ts2_vr_hud[] = {
    0x000C92DF,
    0
};

/* VR: the glows of lights, and of a muzzle's flash (recomp_manual.c,
 * k_ts2_vr_glow): one function's two quads, the glow and its core, drawn
 * through the batch at depth 0.001 with the depth test off. Seen in the
 * headset's diagnostics (RECOMP_TS2_UI_SITES=1): Chicago's lamps, Siberia's
 * tunnel lights, the Tommy gun's flash. */
const uint32_t k_ts2_vr_glow[] = {
    0x001C79F7, 0x001C7A54,
    0
};

/* VR: the menu pointer (recomp_manual.c, k_ts2_vr_menu): the front end's
 * highlight, the bar behind the item picked, then its items' text. Found
 * with RECOMP_TS2_UI_SITES=1 and RECOMP_D3D8_2D_TAGS=1 on the main menu and
 * the Arcade options: the one site whose extent steps down a row at each
 * press (35 pixels there, 25 in the options), and the one whose extent is
 * the list's. */
const uint32_t k_ts2_vr_menu[] = {
    0x000EFCD6, 0x000F15E6,
    0
};

/* VR: MapMaker's cursor (recomp_manual.c, ts2_vr_cursor_move): the pointer
 * to its editor's state, whose +0x30 and +0x34 are the cursor's 16.16
 * position, and the pointer to the screen's origin (+0, +0x14), both read by
 * the cursor's draw (000FEF2C-000FEFCB, drawn at 000FEFD0, found with
 * RECOMP_D3D8_2D_TAGS=1 as the one 16x16 site in MapMaker's editor). The
 * stick's move is sub_00086E80 (hooked below). */
const uint32_t k_ts2_vr_cursor[] = { 0x004AE668, 0x00483F28, 0x000FECD0 };

/* VR: punching (recomp_manual.c, ts2_vr_fists): fists_update, called by
 * hand_update for hand 1 when it holds nothing (0x000B6954); the return
 * address of its pressed query for action 0, which starts a punch (found
 * with RECOMP_TS2_VR_TRACE=1's "pad asked" lines, unarmed in Siberia); and
 * the return address of its call of the hit's sweep, sub_00155220 at
 * 0x000AEBB6; and the animation that poses an instance's nodes,
 * sub_00016850 (both hooked below). */
const uint32_t k_ts2_vr_fists[] = { 0x000AE6F0, 0x000AEE8A, 0x000AEBBB, 0x00016850 };
/* VR: hitting with the gun in hand (ts2_vr_gun_melee): what fists_update
 * calls for its punch's hit -- the sweep (sub_00155220, hooked below), the
 * hit's effect at the point (sub_0002CD80), the damage record's defaults
 * (sub_00051B40), the turn between two headings (sub_00142190, on st0),
 * whether a character sees a point (sub_0005DC80), the damage
 * (sub_000540C0) -- and what it reads: the world's tick this frame
 * (0x0034889C), the game mode (0x004AD80C), the punch's 0.2 and 0.4
 * (0x002200D8, 0x002201A0) and 60 degrees (0x0021FF68). */
void sub_00155220(void);
extern void sub_0002CD80(void);
extern void sub_00051B40(void);
extern void sub_00142190(void);
extern void sub_0005DC80(void);
extern void sub_000540C0(void);
void (*const k_ts2_vr_melee_fn[])(void) = { sub_00155220, sub_0002CD80, sub_00051B40, sub_00142190,
                                            sub_0005DC80, sub_000540C0 };
const uint32_t k_ts2_vr_melee[] = { 0x0034889C, 0x004AD80C, 0x002200D8, 0x002201A0, 0x0021FF68 };
/* VR: crouching by crouching (ts2_vr_crouch_query). The player update
 * sub_001463D0 decides the crouch at 0x0014677D-0x0014681B (player+0xC bit
 * 0): in the profile's toggle mode ([player+0x14]+2 & 4) from the pad query
 * sub_000DA2D0 called at 0x001467C7 (returning to 0x001467CC), else held,
 * from sub_000DA280 called at 0x001467E8 (returning to 0x001467ED); each
 * & action 5's mask (player+0x2C). Toggle's first. */
const uint32_t k_ts2_vr_crouch[] = { 0x001467CC, 0x001467ED };
/* VR: haptics (ts2_play_reload). The hand's own reload, sub_000ACA70(arms,
 * hand, gun), calls the reload sub_000AB9F0 at 0x000ACA83: its return. (A
 * weapon given or picked up fills its clip through the same function, from
 * sub_000B27C0 and sub_000B2A60: no click for those.) The weapon switch,
 * sub_000B24A0, also calls sub_000ACA70 (returning to 0x000B2760) after it
 * empties every clip counter: no reload, no click. */
const uint32_t k_ts2_vr_haptics[] = { 0x000ACA88, 0x000B2760 };
/* SNOW (ts2_snow_draw): the views' post-effect records, 0x94 each, +0x54 the
 * glare mode (rain 1, snow 2; reset at a level's start by sub_000CB320). */
const uint32_t k_ts2_snow[] = { 0x00365398 };

/* VR: GUN SWAY off (recomp_manual.c, ts2_vr_hand_update_still): the
 * constant hand_update takes from a gun's roll (table +0x4C) as it sets its
 * object's +0x7C (just before 0x000B67AB), read from 0x0021FF48. */
const uint32_t k_ts2_vr_sway[] = { 0x0021FF48 };

/* VR: the lights drawn as geometry (recomp_manual.c, ts2_vr_own_glows): the
 * game's glow drawer, called after the scene (from 0x000DE7C5, 0x000DE875;
 * hooked below), and the site of its light test's points (001C7EFF, in
 * sub_001C7EB0; found by the per-site log, RECOMP_D3D8_2D_TAGS). */
const uint32_t k_ts2_vr_lights[] = { 0x001C7920, 0x001C7EFF };

/* VR: a security camera's view (recomp_manual.c, k_ts2_vr_seccam): the
 * monitor's frame round the camera's picture, five rectangles the size of
 * the screen drawn by sub_000C2180 (called through a pointer). Seen in the
 * headset's diagnostics on "Entrance Security Cam 01". While they are drawn
 * the frame is shown on the virtual screen. */
/* VR: Chicago's phone calls kept in the player's view (ts2_vr_scene_camera):
 * the level number's global (written at 0x000A7112; Chicago 0x14), the five
 * booths' camera sequences (sub_0018C230 starts a call: state 9 and the
 * player's camera given sub-mode 0x11 and one of these), the HUD's four
 * letterbox bars (sub_000C8A20 in HUD mode 0xA, the sites the UI wrapper
 * sees), the object-by-id lookup and the call's start (for the PC test).
 * The sequence's step, sub_00035340 (camera_update's sub-mode 0x11, called
 * only at 0x000363F1), is wrapped below. */
extern void sub_000DF1B0(void);
extern void sub_0018C230(void);
const Ts2Scene k_ts2_scene = {
    0x004A46EC, 0x14,
    { 0x00331470, 0x00331540, 0x00331610, 0x003316E0, 0x003317B0, 0 },
    { 0x000C8A96, 0x000C8AAE, 0x000C8AC1, 0x000C8AD7, 0 },
    sub_000DF1B0, sub_0018C230,
};
extern void sub_00035340_gen(void);
void sub_00035340(void) { ts2_vr_scene_camera(sub_00035340_gen); }
/* VR: CUTSCENES First person (ts2_vr_cutscene_camera): the keyframed
 * camera of camera mode 9, sub_00034520 (camera_update calls it at
 * 0x00035ACC), after which the camera is put at the player's eye. */
extern void sub_00034520_gen(void);
void sub_00034520(void) { ts2_vr_cutscene_camera(sub_00034520_gen); }
/* VR: THROWING by hand (ts2_vr_throw_made): the object maker that
 * spawn_shot (sub_000AC650) calls at 0x000AC8DD, sub_00029DA0(kind, ...),
 * which sets a new object's speed (+0x4C) and velocity (+0x40..+0x48); a
 * thrown weapon's object of the player's is given the hand's velocity
 * after it. */
extern void sub_00029DA0_gen(void);
void sub_00029DA0(void) { ts2_vr_throw_made(sub_00029DA0_gen); }

const uint32_t k_ts2_vr_seccam[] = {
    0x000C22CE, 0x000C22E6, 0x000C22F9, 0x000C230C, 0x000C231D, 0x000C234C, 0x000C236B,
    0
};
/* VR research hooks (src/recomp_manual.c, docs/vr/ts2-game-hooks.md).
 * Found in sub_000220A0, the in-level frame: it walks the local players
 * ([0x497028], 0xD3C bytes each, [0x4A46F0] of them), sets 0x497100 to
 * the one being updated and 0x4B2F60 to its camera (player+8); the camera
 * records are [0x4B2F6C], 0xF84 each. 0x4B2F70 is the camera mode that
 * sub_00035930 (camera update) switches on; 0x4AD818 the flags word whose
 * bit 0x20000000 means no player is being simulated. */
const Ts2Vr k_ts2_vr = {
    0x00497028, 0xD3C, 0x004A46F0,
    0x004B2F60, 0x004B2F6C, 0xF84, 0x004B2F70,
    0x004AD818,
    0x00497100,                 /* the player being updated */
    0x002C3468,                 /* weapons: 0x240 each, +0 name text id, +0x10 ammo type */
    0x002C9BE8, 42,             /* weapon slots: 0x24 each, +8/+0xC weapon per hand;
                                 * the Y cycle order is the 42 words at 0x2CADA0 */
    0x00335EA8, 0x003864FC,     /* string tables per language, language in use */
    1584,                       /* text id of slot 0's name: slot n is 1584 + n
                                 * (1589 Luger Pistol, 1590 Luger Pistol (x2)) */
    0x002A0000, 0x00214000,     /* .data (0x2A01E0) and .bss, to 0x4B4000 */
    0x003488A4,                 /* float: game ticks this frame, 0.0 while paused
                                 * (docs/vr/ts2-game-hooks.md, "Game state") */
    0x002CA1D0,                 /* the slots' records, right after the slot table:
                                 * 0x48 each, +0 the name's text id (slot 36 1618
                                 * "Temporal Uplink"); read by the pickup message
                                 * sub_000B5E90 and the weapon list sub_000D8120 */
    /* The HUD's ammo counters (ts2_vr_hud_ammo): called by the in-level HUD
     * sub_000C92F0, returning to 0x000C99A1 (hand 0) and 0x000C99CA (hand
     * 1); laid out from the viewport record at [0x483F28] (+0 left, +4
     * right, +0x18 bottom) less the insets at 0x4A8D00 (left, top, right,
     * bottom); spent rounds at 0x362040 (8 a player, 0x28 each, +0 time
     * left as a float), the ring's write cursor at 0x364310. */
    { 0x000C99A1, 0x000C99CA }, 0x00483F28, 0x004A8D00, 0x00362040, 0x00364310,
    /* The wrist (ts2_vr_hud_wrist): the health and armour ring, sub_000C9250,
     * called by the HUD (sub_000C92F0) returning to 0x000C949B -- its one
     * draw the arc helper at site 0x000C92DF, its record character+0x218,
     * +0x140 seconds left, set to 2.0 by sub_000C4D60 when a segment
     * changes; the radar, sub_000BF8F0, returning to 0x000C9943 (only with
     * [0x4AD818] & 2: Arcade, not Story). */
    { 0x000C949B, 0x000C9943 },
};

/* The HUD's ammo counter for one hand, sub_000BF0A0(arms, 0, hand, gun,
 * side), from the in-level HUD sub_000C92F0 (and the zoomed sight
 * sub_000C2CB0, which VR leaves out): in VR drawn on that hand's gun
 * (ts2_vr_hud_ammo). A spent round falling from it is made by
 * sub_000BDD80 (from the clip's bars, sub_000BEA90): credited to the hand
 * drawing (ts2_vr_hud_round). */
extern void sub_000BF0A0_gen(void);
void sub_000BF0A0(void) { ts2_vr_hud_ammo(sub_000BF0A0_gen, sub_001C98AF); }

/* The HUD's health and armour ring, sub_000C9250 (no arguments), and its
 * radar, sub_000BF8F0: in VR on the off hand's wrist (ts2_vr_hud_wrist). The
 * ring is wrapped, not its arc helper sub_000C4F10, which also draws the
 * pause menu's ring. */
extern void sub_000C9250_gen(void);
void sub_000C9250(void) { ts2_vr_hud_wrist(sub_000C9250_gen, sub_001C98AF, 0); }

/* The weather's snow (the GAMEPLAY page's SNOW, ts2_snow_draw). The weather
 * module (0x001AF0E0-0x001B49A5) reads a level's weather records (level
 * record +0x64/+0x68, 0x8C each, +0 type: 1/2 rain, 3 snow; Siberia, level
 * 0x23, at 0x002F8A68). Its world draw sub_001B4160 calls the snow's,
 * sub_001B1550 (at 0x001B41A3, its only caller: the flakes, texture 0xA6,
 * site 0x001B1C68; the mist; Siberia's doorway haze); its overlay
 * sub_001B48F0 calls the snow's, sub_001B4740 (at 0x001B4933, its only
 * caller: the lens's spray and flakes, the white tint, the glare). */
extern void sub_001B1550_gen(void);
void sub_001B1550(void) { ts2_snow_draw(sub_001B1550_gen, 0); }
extern void sub_001B4740_gen(void);
void sub_001B4740(void) { ts2_snow_draw(sub_001B4740_gen, 1); }
/* The rain's draw on the lens (the GAMEPLAY page's WEATHER ON LENS,
 * ts2_rain_lens): sub_001B3FD0, called by the weather's overlay sub_001B48F0
 * (at 0x001B4920, its only caller) when the level's weather is rain
 * ([0x0040BDC8]); its drops and streaks (sub_001B3AC0, sub_001B0A80,
 * sub_001B7450) and the view's glare (+0x54 = 1). The snow's is
 * sub_001B4740 above, wrapped for SNOW already. */
extern void sub_001B3FD0_gen(void);
void sub_001B3FD0(void) { ts2_rain_lens(sub_001B3FD0_gen); }
/* The weather's mist over the whole screen (ts2_weather_mist): sub_001B0160,
 * called at the end of the rain's world draw (at 0x001B3AA1) and twice in
 * the snow's (0x001B1DAA, 0x001B1DDE); texture 0xA4, four layers. */
extern void sub_001B0160_gen(void);
void sub_001B0160(void) { ts2_weather_mist(sub_001B0160_gen); }
extern void sub_000BF8F0_gen(void);
void sub_000BF8F0(void) { ts2_vr_hud_wrist(sub_000BF8F0_gen, sub_001C98AF, 1); }
extern void sub_000BDD80_gen(void);
void sub_000BDD80(void) { ts2_vr_hud_round(sub_000BDD80_gen); }

/* GAMEPLAY (recomp_manual.c, "Gameplay"): deal_damage sub_000540C0(msg)
 * (every hit; a character's goes on to sub_00053E60), the player's ammo
 * used sub_000B0540 (the AI's goes through sub_000AB470 instead), reload
 * sub_000AB9F0 (eax the gun), a character's health at spawn sub_00052550,
 * an enemy's reaction delay sub_0005D800 (seconds; 0.5 * table 0x2B8A8C by
 * the character's difficulty value + 1.0/0.5/0 by the story's difficulty),
 * an enemy's shot sub_000B1040 (adds arms+0x1390 to the spread). */
extern void sub_000540C0_gen(void);
void sub_000540C0(void) { ts2_play_damage(sub_000540C0_gen); }
extern void sub_000B0540_gen(void);
void sub_000B0540(void) { ts2_play_ammo_use(sub_000B0540_gen); }
extern void sub_000AB9F0_gen(void);
void sub_000AB9F0(void) { ts2_play_reload(sub_000AB9F0_gen); }
/* LIMB LOSS (recomp_manual.c, ts2_play_death): the death of a character,
 * sub_00051CD0(message), called by the damage step sub_00053E60 at 0x00054014
 * when its health is gone. */
extern void sub_00051CD0_gen(void);
void sub_00051CD0(void) { ts2_play_death(sub_00051CD0_gen); }
extern void sub_00052550_gen(void);
void sub_00052550(void) { ts2_play_ai_health(sub_00052550_gen); }
extern void sub_0005D800_gen(void);
void sub_0005D800(void) { ts2_play_reaction(sub_0005D800_gen); }
extern void sub_000B1040_gen(void);
void sub_000B1040(void) { ts2_play_ai_fire(sub_000B1040_gen); }

/* VR hooks: where each is, by what it does (src/recomp_manual.c says why
 * each is the place). view_sway is sub_00140E10: its one caller, the
 * player update sub_001463D0, builds the forward vector from yaw and pitch
 * (player+0x148/+0x14C) and the sway it sets, straight after it returns.
 * read_sticks is sub_00148160 (look and move sticks, actions 0x20/0x21,
 * 0x1E/0x1F, through sub_00140770). aim_update is sub_00144890 (crosshair,
 * aim direction, aim-mode trace). fire is sub_000B0670 (eax = hand, sets
 * hand+0x54). spawn_shot is sub_000AC650 (one projectile; 17 call sites, the bots' too). */
extern void sub_00140E10_gen(void);
void sub_00140E10(void) { ts2_vr_view_sway(sub_00140E10_gen); }

/* The world at the console's pace, drawn at the headset's (ts2_frame_ticks).
 * The level's loop is sub_00168E60: the level's frame sub_000220A0 (its one
 * caller), then frame_ticks sub_001ADF80, the ticks for the next frame: the
 * vblank count (sub_001C8190, the D3D vblank counter 0x47C5E8) taken into
 * 0x40BC50, its last into 0x48A990 (moved to 0x48A98C first), the difference
 * into 0x348898 clamped to 1..3 (and its float 0x3488A0), the ticks into
 * 0x34889C (float 0x3488A4; 0 and 0.0 while paused), added up in 0x40BC54.
 * In sub_000220A0, while not paused (0x4A43E8 zero): the world's step
 * sub_000DDAA0 (the clock's add, sub_000A9290, the objects), the cameras
 * that are not players', each player's sub_00126E30 -> sub_000DDFD0, which
 * runs the player update sub_001463D0, camera_update sub_00035930 (which
 * marks the camera drawn: +0x21C bit 0x20, cleared for all at 0x22160) and
 * the weapons sub_000B72F0 (whose shots, sub_000AC650, divide by the
 * ticks); then sub_00043F80 and sub_000DDC10 (a pass over the objects by
 * their own clocks, and the sound's listener: fine at 0). */
static const Ts2FrameClock k_ts2_frame_clock = {
    0x0040BC50u, 0x0048A98Cu, 0x00348898u, 0x0034889Cu, 0x003488A0u, 0x003488A4u, 0x0040BC54u
};
extern void sub_001ADF80_gen(void);
void sub_001ADF80(void) { ts2_frame_ticks(sub_001ADF80_gen, &k_ts2_frame_clock); }
extern void sub_000220A0_gen(void);
/* The level's entities (the rooms' things too): the list at [0x3EC504],
 * 0x288 each, [0x494C0C] of them (+0x1C flags, +0x30/+0x38 the cameras that
 * drew it / have its matrices built, +0x3C its model: +4 bones, +8..+0x14
 * this camera's matrices); sub_0014D0F0, in the world's step, clears the
 * bits and pointers each step (ts2_level_frame says why that matters). */
static const Ts2Entities k_ts2_entities = { 0x003EC504u, 0x00494C0Cu, 0x288u, 0x0038C0F4u };
void sub_000220A0(void) { ts2_level_frame(sub_000220A0_gen, &k_ts2_entities, &k_ts2_frame_clock); }
extern void sub_000DDAA0_gen(void);
void sub_000DDAA0(void) { ts2_world_step(sub_000DDAA0_gen, 1); }
extern void sub_00043F80_gen(void);
#include "../../src/ts2_crowd.h"
void sub_00043F80(void)
{
    ts2_world_step(sub_00043F80_gen, 8);
#ifdef __ANDROID__
    if (!ts2_drawing_only() && ts2_vr_stereo_now())
        ts2_crowd_detail();
#endif
}
extern void sub_000B72F0_gen(void);
void sub_000B72F0(void) { ts2_world_step(sub_000B72F0_gen, 4); }
extern void sub_001463D0_gen(void);
void sub_001463D0(void) { ts2_player_step(sub_001463D0_gen); }
extern void sub_00148160_gen(void);
void sub_00148160(void) { ts2_vr_sticks(sub_00148160_gen); }
extern void sub_00144890_gen(void);
void sub_00144890(void) { ts2_vr_aim(sub_00144890_gen); }
extern void sub_000B0670_gen(void);
void sub_000B0670(void) { ts2_vr_fire(sub_000B0670_gen); }
extern void sub_000AC650_gen(void);
void sub_000AC650(void) { ts2_vr_shot(sub_000AC650_gen); }

/* VR: each of a pair of guns on its own trigger (src/recomp_manual.c, "4b").
 * hand_update is sub_000B6450(hand, number), called by player_weapons
 * sub_000B72F0 for hand 1 (+0x528) then hand 0 (+0x1D4); its turn rule is
 * at 0x000B6B24-0x000B6BD8. The pad queries take a pad and return a game
 * button mask: held is sub_000DA2D0 (84 callers), newly pressed
 * sub_000DA280 (current & ~previous; 19 callers). Both are acted on only
 * while hand_update runs for player 1 with two guns. */
/* VR: camera_update is sub_00035930 (its camera_setup call reads the field
 * of view from camera+0x324 at 0x000359F1; the pixels-per-unit scale is
 * worked out at 0x00036D90 and stored at camera+0x268 at 0x00036DAA). */
extern void sub_00035930_gen(void);
void sub_00035930(void) { ts2_camera_update(sub_00035930_gen); }
extern void sub_000B6450_gen(void);
void sub_000B6450(void) { ts2_vr_hand_update(sub_000B6450_gen); }
extern void sub_000DA2D0_gen(void);
void sub_000DA2D0(void) { ts2_vr_pad_held(sub_000DA2D0_gen); }
extern void sub_000DA280_gen(void);
void sub_000DA280(void) { ts2_vr_pad_pressed(sub_000DA280_gen); }
/* VR: the death camera's skip (ts2_vr_dead_skip): the held query in the
 * dead state's update sub_00145E10, called at 0x00145FE1 for action 2. */
const uint32_t k_ts2_dead_skip = 0x00145FE6u;
/* ... and the game type it reads there (0x00145F89) to set the death
 * camera's length: 600 ticks for types 3, 4, 5, 6, 8 and 0x10, 180 for the
 * rest (the respawn hold-off, ts2_vr_dead_skip). */
const uint32_t k_ts2_dead_mode = 0x004AD810u;
/* VR: the level's end screen (ts2_vr_level_end_screen): the level state,
 * 4 at a level's end (a death in Story, the level won or failed, an Arcade
 * match over) and 5 to 8 after it, and the per-player menu records, 0x7AC
 * bytes each, bit 0 of the first word the menu open (as sub_000CBFF0 reads
 * it, by the player's number at player+4); the end screen is opened by
 * sub_000D2490. */
const uint32_t k_ts2_level_end[3] = { 0x004AD6A4u, 0x004AE69Cu, 0x7ACu };
/* The screen effects (ts2_fade_trace): the per-view records at 0x365398,
 * 0x94 bytes each, the one in use by [[0x4B2F60]+0x214] (sub_000C9F10);
 * cleared every tick (sub_000CB320) and drawn at the frame's end
 * (sub_000CB930): +0x28..+0x34 the blended colour B, G, R, A (the level's
 * end turns it red, its alpha the level-state timer at 0x4AD698 over the
 * end's length, in sub_001463D0), +0x38..+0x40 an added colour, +0x18 and
 * +0x24 two grey flashes. */
const uint32_t k_ts2_screen_fx[4] = { 0x00365398u, 0x94u, 0x004B2F60u, 0x004AD698u };
/* The game's mode bits, bit 1 Arcade (not Story), as the radar's test reads
 * them (k_ts2_vr_hud's wrist note). */
const uint32_t k_ts2_mode_bits = 0x004AD818u;
/* VR: the effects pass's coloured rectangle over the view, sub_000CA4E0(mode,
 * b, g, r, a), called twice by sub_000CB930 (the blended and the added
 * colour): a quad at z 1.0 reserved in the 2D batch (sub_001C8E35) by
 * sub_001B7430 and drawn when the batch is flushed (sub_001C98AF). In a
 * Story death it is left out in VR while red (ts2_vr_fade_rect). */
extern void sub_000CA4E0_gen(void);
void sub_000CA4E0(void) { ts2_vr_fade_rect(sub_000CA4E0_gen); }
/* VR: MapMaker's cursor moved by the stick, once a frame (k_ts2_vr_cursor). */
extern void sub_00086E80_gen(void);
void sub_00086E80(void) { ts2_vr_cursor_move(sub_00086E80_gen); }
/* VR: MapMaker's overlay, which draws its cursor (k_ts2_vr_cursor[2]). */
extern void sub_000FECD0_gen(void);
void sub_000FECD0(void) { ts2_vr_cursor_draw(sub_000FECD0_gen); }
/* VR: the game's glows drawn, then VR's own (k_ts2_vr_lights). */
extern void sub_001C7920_gen(void);
void sub_001C7920(void) { ts2_vr_own_glows(sub_001C7920_gen); }
/* VR: the fists' update, where a punch starts (k_ts2_vr_fists). */
extern void sub_000AE6F0_gen(void);
void sub_000AE6F0(void) { ts2_vr_fists(sub_000AE6F0_gen); }
/* VR: the punch's sweep, given the fist on the controller (k_ts2_vr_fists). */
extern void sub_00155220_gen(void);
void sub_00155220(void) { ts2_vr_punch_sweep(sub_00155220_gen); }
/* VR: an instance's animation; the fists' pose written after it (k_ts2_vr_fists). */
extern void sub_00016850_gen(void);
void sub_00016850(void) { ts2_vr_fist_anim(sub_00016850_gen); }

/* VR: the first-person weapon (src/recomp_manual.c, "6. The first-person
 * weapon"). view_model is sub_000AF8A0: called from the in-level draw
 * sub_000DE610 after the scene (sub_0001DA30) when the camera's +0x21C has
 * bit 4; for the player being drawn ([0x497100]) it draws room 0xC9 +
 * player+4 through sub_0014E6F0 in layers 0, 2, 1, then sub_000AF440 for
 * hand 0 / gun 0 (player+0x1D4, arms+0xD0) and hand 1 / gun 1 (+0x528,
 * +0x408). draw_instance is sub_0012A5F0(instance, layer, ...), which
 * sub_0014E6F0 calls once per object with the object's +0x3C: in that list,
 * one object per hand (hand+0x44, arm and gun in one model), so each gun
 * of a pair is its own call (docs/vr/ts2-game-hooks.md, 6). */
extern void sub_000AF8A0_gen(void);
void sub_000AF8A0(void) { ts2_vr_view_model(sub_000AF8A0_gen); }
/* A hand's muzzle flash, sub_000AF440(hand, gun), called by view_model for
 * hand 0 (player+0x1D4) and hand 1 (+0x528): tagged with its hand
 * (ts2_vr_flash), the 2D batch (sub_001C98AF) drawn around it. */
/* The game's flat sight while zoomed, sub_000C2CB0 (called by the HUD,
 * sub_000C8A20): left out in VR while the scope's lens is up
 * (ts2_vr_scope_overlay). */
/* The room-to-room pass, sub_0001F450 (called through a pointer): run on a
 * finer viewport in VR so far doorways do not round to nothing
 * (ts2_vr_portals); the viewport record's pointer is at 0x00483F28, the
 * number of rooms at 0x004B33DC. */
/* A light's glow queued, sub_001C7DA0, by sub_001299F0 (returning to
 * 0x0012A1F5) with the light's world position in its frame; the queue's
 * count at 0x0046AF58; the size's constants at 0x0021FF80 (a dim glow's
 * brightness) and 0x00221AC0 (its scale) (ts2_vr_glow_add). */
extern void sub_001C7DA0_gen(void);
void sub_001C7DA0(void)
{
    ts2_vr_glow_add(sub_001C7DA0_gen, 0x0012A1F5u, 0x0046AF58u, 0x0021FF80u, 0x00221AC0u);
}
extern void sub_0001F450_gen(void);
void sub_0001F450(void) { ts2_vr_portals(sub_0001F450_gen, 0x00483F28u, 0x004B33DCu); }
/* ... and in VR from where the head is: the room a point reaches moving
 * from another, sub_0001FDC0(from, room, step, 0) -> room, as camera_update
 * moves its camera between rooms (0x00035F36). */
extern void sub_0001FDC0(void);
void (*const k_ts2_vr_room_step)(void) = sub_0001FDC0;
/* ... and whether a lamp has open sky above it (ts2_vr_outdoor_lamps): the
 * level ray cast sub_00020160(room, from, step, endless, hit, ...), 0 for
 * endless making it a segment as long as the step, nonzero on a hit (aim
 * mode's trace, 0x00144CD3; the camera's, 0x000DE2F5). */
extern void sub_00020160(void);
void (*const k_ts2_vr_ray_cast)(void) = sub_00020160;

/* CPU: the game's small maths routines run natively, bit for bit the lifted
 * code's (src/recomp_manual.c, "The game's small maths, run natively"): the
 * 4x4 matrix multiply sub_000E6AA0(out, a, b), a point through a matrix to
 * four components sub_000E6C80(m, v, out) and to three in place
 * sub_000E6BB0(m, v), the identity sub_000E6470(m), and the CRT's _ftol2
 * sub_001D2754. */
extern void sub_000E6AA0_gen(void);
void sub_000E6AA0(void) { ts2_native_m4_mul(sub_000E6AA0_gen); }
extern void sub_000E6C80_gen(void);
void sub_000E6C80(void) { ts2_native_point4(sub_000E6C80_gen); }
extern void sub_000E6BB0_gen(void);
void sub_000E6BB0(void) { ts2_native_point3(sub_000E6BB0_gen); }
extern void sub_000E6470_gen(void);
void sub_000E6470(void) { ts2_native_identity(sub_000E6470_gen); }
extern void sub_001D2754_gen(void);
void sub_001D2754(void) { ts2_native_ftol(sub_001D2754_gen); }

/* VR: the game's heat haze replaced by VR's own (src/recomp_manual.c, "Heat
 * haze, VR's own"): a flame heating the screen's cells, sub_000CA7C0(camera,
 * screen x y z, z/w, strength), called only by the flame drawer sub_000B80E0
 * (at 0x000B84B7, the flame's position still in esi); and the camera
 * effects pass's grid that bends the hot cells, sub_000CA8F0 (called by
 * sub_000CB930 at 0x000CBAB9). */
extern void sub_000CA7C0_gen(void);
void sub_000CA7C0(void) { ts2_vr_heat(sub_000CA7C0_gen); }
extern void sub_000CA8F0_gen(void);
void sub_000CA8F0(void) { ts2_vr_haze_grid(sub_000CA8F0_gen); }
extern void sub_000C2CB0_gen(void);
void sub_000C2CB0(void) { ts2_vr_scope_overlay(sub_000C2CB0_gen); }
/* The scoped rifle's flat zoom sight (HUD mode 5, sub_000C2A20(x, y),
 * called by the HUD at 0x000C8C7D, which pops its arguments), left out in
 * VR as the sniper's is: the aim mode that opens it is kept off
 * (ts2_vr_aim_mode), this in case. */
extern void sub_000C2A20_gen(void);
void sub_000C2A20(void) { ts2_vr_scope_overlay(sub_000C2A20_gen); }
/* The SBP90 Machinegun's rear screen, sub_000AD750 (the gun model's draw
 * callback 9, registered by sub_000B2340 at 0x000B246C for weapon 24; reached
 * only through that pointer): drawn into the screen's top-left corner and
 * copied onto the gun, left out in VR (ts2_vr_sbp90_screen). */
extern void sub_000AD750_gen(void);
void sub_000AD750(void) { ts2_vr_sbp90_screen(sub_000AD750_gen); }
/* Props' screens painted into the screen's corner and copied out, the same
 * way (ts2_vr_screen_to_texture), each reached only through the draw
 * callback a prop registers with sub_0014A400: sub_001776E0 and
 * sub_00177160 (callback 9, registered at 0x00178F01 and 0x00178F4F),
 * sub_00187480 (at 0x00189DC9 and 0x00189EAF) and sub_0016AE30 (at
 * 0x0016EFF9). Every other caller of the copy is handled already: camera
 * views (sub_00033220), a monitor's static (sub_00034A30), the handheld's
 * map (sub_000E60C0), the SBP90, and the camera effects pass's
 * full-screen copy (sub_000CA330). */
extern void sub_001776E0_gen(void);
void sub_001776E0(void) { ts2_vr_screen_to_texture(sub_001776E0_gen, 0x001776E0u); }
extern void sub_00177160_gen(void);
void sub_00177160(void) { ts2_vr_screen_to_texture(sub_00177160_gen, 0x00177160u); }
extern void sub_00187480_gen(void);
void sub_00187480(void) { ts2_vr_screen_to_texture(sub_00187480_gen, 0x00187480u); }
extern void sub_0016AE30_gen(void);
void sub_0016AE30(void) { ts2_vr_screen_to_texture(sub_0016AE30_gen, 0x0016AE30u); }
/* The handheld's whole map pass the same way (sub_000E60C0, which draws the
 * map into the corner and copies it, returning to 0x000E640D): its sites listed above
 * kept their pixels, but anything else it draws there (the targeting
 * reticle in Space Station) was placed by no site and went onto the HUD's
 * plane. */
extern void sub_000E60C0_gen(void);
void sub_000E60C0(void) { ts2_vr_screen_to_texture(sub_000E60C0_gen, 0x000E60C0u); }

/* The game's aim mode, sub_00140B00 (action 4, called once by the player
 * update at 0x001468FC): kept off out of camera views in VR (ts2_vr_aim_mode). */
extern void sub_00140B00_gen(void);
void sub_00140B00(void) { ts2_vr_aim_mode(sub_00140B00_gen); }

/* The boss's health bar: sub_000C8F00 (the name, panel and segments, from
 * the boss's +0x218 record) and the helicopter's second box sub_000C5AC0,
 * both called only by the in-level HUD sub_000C92F0 (0x000C9AD3,
 * 0x000C9B5C, 0x000C9C0F; 0x000C9CB1) for [player+0x924] by its type (the
 * helicopter 0x1C9, ob/dam/apache.xbr): on the HUD plane in VR
 * (ts2_vr_hud_boss). */
extern void sub_000C8F00_gen(void);
void sub_000C8F00(void) { ts2_vr_hud_boss(sub_000C8F00_gen, sub_001C98AF); }
extern void sub_000C5AC0_gen(void);
void sub_000C5AC0(void) { ts2_vr_hud_boss(sub_000C5AC0_gen, sub_001C98AF); }
extern void sub_000AF440_gen(void);
void sub_000AF440(void) { ts2_vr_flash(sub_000AF440_gen, sub_001C98AF); }
/* The particles' pass, every type through the flame drawer sub_000B80E0
 * into the 2D batch (sub_001C98AF), called at 0x00088C70, 0x00088EF1,
 * 0x0008F3B5 and 0x000B92FF: drawn as the world's sprites, never taken for
 * a muzzle flash at the game's own gun (ts2_vr_particles). */
extern void sub_000B8710_gen(void);
void sub_000B8710(void) { ts2_vr_particles(sub_000B8710_gen, sub_001C98AF); }
/* The effects' pass the same way: sub_00139FE0 (called by the world's draw
 * sub_000DE610 alone, returning to 0x000DE6E2, 0x000DE7CF, 0x000DE857) goes through
 * the lists of effects (their types at 0x2D3F30, 0x80 each: sparks, smoke,
 * spray, liquid from a shot barrel), many of them sprites the game projects
 * itself. In a batch shared with other sprites nearer than the world,
 * Chicago's whisky was taken for 2D and followed the view. */
extern void sub_00139FE0_gen(void);
void sub_00139FE0(void) { ts2_vr_particles(sub_00139FE0_gen, sub_001C98AF); }
/* The particle pool's two makers, sub_000B8B30 and sub_000B8CA0 (type,
 * owner, where, velocity, size; their 359 bytes alike), called for the
 * guns by fire (0x000B0C6D), the hand's firing start sub_000B35C0
 * (0x000B3C4C, 0x000B3C6C), its update sub_000B52B0 (0x000B5455,
 * 0x000B5471) and the fire frame's effects sub_000ACBA0 (0x000AD102,
 * 0x000AD158), and for a thrown object's trail by sub_00025920: a gun's
 * effects start at the gun in the hand (ts2_vr_fx_spawn). sub_000ACBA0 is
 * (hand, gun), called by the hand's fire frame sub_000B3E10 at 0x000B49A1
 * (ts2_vr_fx_fire_frame). */
extern void sub_000B8B30_gen(void);
void sub_000B8B30(void) { ts2_vr_fx_spawn(sub_000B8B30_gen); }
extern void sub_000B8CA0_gen(void);
void sub_000B8CA0(void) { ts2_vr_fx_spawn(sub_000B8CA0_gen); }
extern void sub_000ACBA0_gen(void);
void sub_000ACBA0(void) { ts2_vr_fx_fire_frame(sub_000ACBA0_gen); }
/* The gun's muzzle as its model is posed now, into the hand record
 * (player, hand, gun, which point), called by fire (0x000B0B87), the hand's
 * firing start (0x000B3B75), the overheat's update (0x000B5387) and once at
 * 0x000B611D: the effects made there next start from it, at the gun in the
 * hand (ts2_vr_muzzle_now). */
extern void sub_000AC220_gen(void);
void sub_000AC220(void) { ts2_vr_muzzle_now(sub_000AC220_gen); }
extern void sub_0012A5F0_gen(void);
void sub_0012A5F0(void) { ts2_vr_instance_draw(sub_0012A5F0_gen, sub_001C98AF); }

/* VR: the Homing Launcher's lock-on markers, sub_000C3E60 (called by the
 * HUD's crosshair routine sub_000C83B0 at 0x000C8844 while weapon 14 is
 * held, and at 0x000C7EA5): drawn at each target in the world
 * (ts2_vr_lock_marks). */
extern void sub_000C3E60_gen(void);
void sub_000C3E60(void) { ts2_vr_lock_marks(sub_000C3E60_gen); }
/* HUD type 8. The mounted sight is fixed to the screen. When aiming
 * independently, keep its world-space locks and use the stereo dot. */
extern void sub_000C7D40_gen(void);
void sub_000C7D40(void)
{
    if (ts2_turret_stick(ts2_vr_current()) && ts2_vr_live(ts2_vr_current()))
        sub_000C3E60();
    else
        sub_000C7D40_gen();
}

/* VR: the player's own sounds at the head and the gun (ts2_own_sound_start, _place).
 * sound_start is sub_001C6210 (cdecl, ten arguments: the second the
 * position's pointer or 0, the eighth the flags; the slot's index back, 1
 * to 64, or -1), which copies the position into its slot; sound_place is
 * sub_001C6090, the position's pointer in esi (the caller's at the start,
 * the slot's +4 on every later frame, from sub_001C67C0). The slots: from
 * 0x00451F68, 0x2C bytes each, 64 of them. */
const uint32_t k_ts2_sound_slots[3] = { 0x00451F68u, 0x2Cu, 64u };
extern void sub_001C6210_gen(void);
void sub_001C6210(void) { ts2_own_sound_start(sub_001C6210_gen); }
extern void sub_001C6090_gen(void);
void sub_001C6090(void) { ts2_own_sound_place(sub_001C6090_gen); }

/* VR: the echo room by room (ts2_room_echo_frame). The level's rooms: the
 * pointer to their table at 0x003534D4 (0xB0 bytes a room, from index 1;
 * +0x6C the room's box, its least corner then its greatest), set as the
 * level loads by sub_00021050, and their count at 0x004B33DC, by which
 * sub_0001E270 finds the rooms a point is in. */
const uint32_t k_ts2_room_table[2] = { 0x003534D4u, 0x004B33DCu };

/* VR: sounds heard through walls (ts2_sound_occlusion), through the level
 * ray cast above (k_ts2_vr_ray_cast). The number of rooms at 0x004B33DC
 * (no level loaded while 0); the cast's two records of its last hit, 0x14
 * bytes each from 0x0039B11C (written by the mesh test sub_0012AFA0 and
 * copied by sub_0012AF40, read back by the game through sub_0012AF80),
 * kept and put back around each query; and the object kinds (+0xC) left
 * out of the test, 0x78 as the AI code's casts pass it (0x0005D057,
 * 0x0005D195, 0x00062ABD): characters (8) and kinds 0x10, 0x20, 0x40. */
const uint32_t k_ts2_sound_occlusion[3] = { 0x004B33DCu, 0x0039B11Cu, 0x78u };

/* Texts in each language's string table (the five tables laid end to end;
 * ts2_vr_quest_text reads no further). */
const int k_ts2_text_count = 2770;
