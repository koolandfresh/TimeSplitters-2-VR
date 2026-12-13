/*
 * TimeSplitters 2, PAL release: where the overrides in src/recomp_manual.c
 * attach. Certificate region 0x4, version 2, default.xbe SHA-1
 * 2809eb147385723eaa90c425be89ee4db033fc5a. Every sub_XXXXXXXX here is an
 * address in that exact XBE.
 *
 * src/recomp_manual.c includes this, after the hooks it calls, when
 * src/recomp/ts2_region.h says the PAL release was lifted, and
 * scripts/build.py gives the lifter the two together (see the end of
 * recomp_manual.c). The reasons for each override are beside its hook there.
 */

/* camera_setup is sub_00032DC0(near, far, aspect, fov_degrees);
 * build_projection is sub_000E6E30. */
extern void sub_00032DC0_gen(void);
void sub_00032DC0(void) { ts2_camera_setup(sub_00032DC0_gen); }

/* front_end_scene is sub_0009F1C0, which builds its camera through
 * sub_00095CE0. */
extern void sub_0009F1C0_gen(void);
void sub_0009F1C0(void) { ts2_front_end_scene(sub_0009F1C0_gen); }

/* present is sub_001CC530, the once-a-frame present (it calls
 * D3DDevice_Swap). */
extern void sub_001CC530_gen(void);
void sub_001CC530(void) { ts2_present(sub_001CC530_gen); }

/* reserve is sub_001C9265(primitive, format, ?, count) and flush is
 * sub_001C9CDF. A reservation that does not fit draws the batch itself, by
 * its own way: sub_001C967C calls the draw. */
extern void sub_001C9CDF(void);
extern void sub_001C9265_gen(void);
void sub_001C9265(void) { ts2_ui_reserve(sub_001C9265_gen, sub_001C9CDF); }
extern void sub_001C9CDF_gen(void);
void sub_001C9CDF(void) { ts2_ui_batch_flush(sub_001C9CDF_gen); }

/* The engine's shared drawing functions, whose callers are the sites. */
extern void sub_001B6290_gen(void);
void sub_001B6290(void) { ts2_ui_enter(); sub_001B6290_gen(); ts2_ui_leave(); }
extern void sub_001B6620_gen(void);
void sub_001B6620(void) { ts2_ui_enter(); sub_001B6620_gen(); ts2_ui_leave(); }
extern void sub_001C1328_gen(void);
void sub_001C1328(void) { ts2_ui_enter(); sub_001C1328_gen(); ts2_ui_leave(); }
extern void sub_001B5E80_gen(void);
void sub_001B5E80(void) { ts2_ui_enter(); sub_001B5E80_gen(); ts2_ui_leave(); }
extern void sub_001B58E0_gen(void);
void sub_001B58E0(void) { ts2_ui_enter(); sub_001B58E0_gen(); ts2_ui_leave(); }
extern void sub_001B6A20_gen(void);
void sub_001B6A20(void) { ts2_ui_enter(); sub_001B6A20_gen(); ts2_ui_leave(); }
extern void sub_001B7A00_gen(void);
void sub_001B7A00(void) { ts2_ui_enter(); sub_001B7A00_gen(); ts2_ui_leave(); }
extern void sub_001B56D0_gen(void);
void sub_001B56D0(void) { ts2_ui_enter(); sub_001B56D0_gen(); ts2_ui_leave(); }
extern void sub_00058360_gen(void);
void sub_00058360(void) { ts2_ui_enter(); sub_00058360_gen(); ts2_ui_leave(); }
extern void sub_001B5DA0_gen(void);
void sub_001B5DA0(void) { ts2_ui_enter(); sub_001B5DA0_gen(); ts2_ui_leave(); }
extern void sub_001B3ED0_gen(void);
void sub_001B3ED0(void) { ts2_ui_enter(); sub_001B3ED0_gen(); ts2_ui_leave(); }
extern void sub_000C4F80_gen(void);
void sub_000C4F80(void) { ts2_ui_enter(); sub_000C4F80_gen(); ts2_ui_leave(); }
extern void sub_001B79B0_gen(void);
void sub_001B79B0(void) { ts2_ui_enter(); sub_001B79B0_gen(); ts2_ui_leave(); }
extern void sub_001B7860_gen(void);
void sub_001B7860(void) { ts2_ui_enter(); sub_001B7860_gen(); ts2_ui_leave(); }
extern void sub_001B7950_gen(void);
void sub_001B7950(void) { ts2_ui_enter(); sub_001B7950_gen(); ts2_ui_leave(); }
extern void sub_000AA5F0_gen(void);
void sub_000AA5F0(void) { ts2_ui_enter(); sub_000AA5F0_gen(); ts2_ui_leave(); }
extern void sub_000AABF0_gen(void);
void sub_000AABF0(void) { ts2_ui_enter(); sub_000AABF0_gen(); ts2_ui_leave(); }
extern void sub_000AA670_gen(void);
void sub_000AA670(void) { ts2_ui_enter(); sub_000AA670_gen(); ts2_ui_leave(); }
extern void sub_00138FE0_gen(void);
void sub_00138FE0(void) { ts2_ui_enter(); sub_00138FE0_gen(); ts2_ui_leave(); }
extern void sub_001AB7C0_gen(void);
void sub_001AB7C0(void) { ts2_ui_enter(); sub_001AB7C0_gen(); ts2_ui_leave(); }
extern void sub_001AC790_gen(void);
void sub_001AC790(void) { ts2_ui_enter(); sub_001AC790_gen(); ts2_ui_leave(); }
extern void sub_001ACD50_gen(void);
void sub_001ACD50(void) { ts2_ui_enter(); sub_001ACD50_gen(); ts2_ui_leave(); }
extern void sub_001ACDD0_gen(void);
void sub_001ACDD0(void) { ts2_ui_enter(); sub_001ACDD0_gen(); ts2_ui_leave(); }
extern void sub_001ACE30_gen(void);
void sub_001ACE30(void) { ts2_ui_enter(); sub_001ACE30_gen(); ts2_ui_leave(); }
extern void sub_001ACE90_gen(void);
void sub_001ACE90(void) { ts2_ui_enter(); sub_001ACE90_gen(); ts2_ui_leave(); }
extern void sub_001AD150_gen(void);
void sub_001AD150(void) { ts2_ui_enter(); sub_001AD150_gen(); ts2_ui_leave(); }
extern void sub_001AD1D0_gen(void);
void sub_001AD1D0(void) { ts2_ui_enter(); sub_001AD1D0_gen(); ts2_ui_leave(); }
extern void sub_001B7520_gen(void);
void sub_001B7520(void) { ts2_ui_enter(); sub_001B7520_gen(); ts2_ui_leave(); }

/* Extra characters from mods (ts2_chars_main and the Gallery hooks in
 * recomp_manual.c). main is sub_000D99F0(argc, argv), called from the CRT's
 * start-up (sub_001CF35A); the tables are patched before it runs. The
 * Gallery's grid is built by sub_00099960 (it sets 14 columns and 9 rows
 * last) and drawn by sub_00098F40, whose cells are 0.45 (0x00222534) of a
 * portrait apart. docs/formats/roster.md has the tables. */
extern void sub_000D99F0_gen(void);
void sub_000D99F0(void) { ts2_chars_main(sub_000D99F0_gen); }
extern void sub_00099960_gen(void);
void sub_00099960(void) { ts2_gallery_build(sub_00099960_gen); }
extern void sub_00098F40_gen(void);
void sub_00098F40(void) { ts2_gallery_draw(sub_00098F40_gen); }
/* sub_0008FAE0 draws a Select Character item, finding its portrait by chr
 * id among the roster's first 127 entries: the one search the XBE patches
 * cannot widen (its bound is an imm8). */
extern void sub_0008FAE0_gen(void);
void sub_0008FAE0(void) { ts2_chars_item_draw(sub_0008FAE0_gen); }

/* Loose mod files inside the paks (ts2_paks_* in recomp_manual.c, which
 * says how the game finds a file). sub_00085DB0(path, into_memory, heap)
 * mounts a pak into the table at 0x358A38 (25 records of 0x20, count at
 * 0x358A18): the mods' files go into its directory there. sub_000864B0
 * (name, buffer, size) seeks and reads a file and sub_00086880(name, buffer,
 * size) starts an overlapped read of one (sub_00086970 polls it while
 * 0x358D88 is set): a mod's file is read from the mod. sub_00086300 and
 * sub_000860A0 are the game's lookups (P4CK, P8CK), which leave the record
 * they found the file in at 0x358A30. */
extern void sub_00086300(void);
extern void sub_000860A0(void);
const Ts2Paks k_ts2_paks = {
    0x00358A38, 0x00358A18, 25,   /* the table, its count, its size */
    0x00358A30, 0x00358D88,       /* the last lookup's record; a read pending */
    sub_00086300, sub_000860A0,
};
extern void sub_00085DB0_gen(void);
void sub_00085DB0(void) { ts2_paks_mount(sub_00085DB0_gen); }
extern void sub_000864B0_gen(void);
void sub_000864B0(void) { ts2_paks_read(sub_000864B0_gen); }
extern void sub_00086880_gen(void);
void sub_00086880(void) { ts2_paks_read_async(sub_00086880_gen); }

/* The roster and the texture list are where config/pal/xbe_patches.json
 * moved them: the section TS2ROSTER at 0x004CE000 (the roster, 127 + 32
 * entries, at +0; the texture list, 548 + 32 entries from 0x004CF800, whose
 * paths are at +8). That file is applied by every PAL lift (scripts/build.py),
 * and src/recomp/ts2_region.h says so. */
#ifndef TS2_XBE_PATCHES_SHA1
#  error "the PAL release is lifted with config/pal/xbe_patches.json; lift again with scripts/build.py --relift"
#endif
const Ts2Roster k_ts2_roster = {
    0x004CE000, 159, 127, 127,  /* roster: slots, the first spare one, sub_0008FAE0's reach */
    0x002AA060, 162,      /* character definitions */
    0x004CF808, 580,      /* texture list (the paths), with the spare slots' portraits */
    470, 12,              /* chrblank_atom .. chrblank_west */
    0x003362F0, 5, 2770,  /* string tables: English, French, German, Italian, Spanish */
    0x0035C80C, 0x0035F4A4, 0x00222534,  /* Gallery: columns, rows, cell scale */
    625,                  /* Gallery descriptions: text 625 + chr id (sub_00099430) */
};

/* Where TimeSplitters 2 (PAL, this XBE) draws what. Sites are return
 * addresses in the game's UI code. Ends at site 0.
 *
 * Built from the front end, screen by screen: frames captured with
 * RECOMP_TS2_UI_SITES=1, each site drawn alone and each left out with
 * d3d8_replay --each-tag / --each-tag-hidden, and the table tried on the
 * captures with --place before it went in here. The rule: whatever covers
 * the screen spans the picture, the side decorations and the header's
 * left and right ends go to the edges of it, and everything a player
 * reads stays in proportion in the middle. A full-screen pass left to the
 * renderer's width guess was sometimes kept at 4:3, and its edge showed
 * as a seam down both old borders on every screen. */
const Ts2UiPlace k_ts2_ui_places[] = {
    /* Full-screen quads, fades and post passes (the glow over the frame). */
    { 0x000224CA, TS2_UI_STRETCH }, { 0x000224F3, TS2_UI_STRETCH },
    { 0x00022520, TS2_UI_STRETCH }, { 0x00022548, TS2_UI_STRETCH },
    { 0x00022635, TS2_UI_STRETCH }, { 0x00022650, TS2_UI_STRETCH },
    { 0x0002266B, TS2_UI_STRETCH }, { 0x0002268A, TS2_UI_STRETCH },
    { 0x000CA02A, TS2_UI_STRETCH }, { 0x000CA2C1, TS2_UI_STRETCH },
    { 0x000CA52A, TS2_UI_STRETCH },
    /* Backdrop: the tunnel ring, the title screen's nebula, the footer. */
    { 0x000887E3, TS2_UI_STRETCH }, { 0x000B85C9, TS2_UI_STRETCH },
    { 0x0008990F, TS2_UI_STRETCH },
    /* Header banner and the rules under and below it. */
    { 0x00089714, TS2_UI_STRETCH }, { 0x000897AE, TS2_UI_STRETCH },
    { 0x0008985F, TS2_UI_STRETCH }, { 0x0008988A, TS2_UI_STRETCH },
    { 0x000898B2, TS2_UI_STRETCH }, { 0x00089937, TS2_UI_STRETCH },
    /* Left edge: the scrolling binary, the logo and the screen's name
     * beneath it, the button hints. */
    { 0x000885C5, TS2_UI_LEFT }, { 0x0008861D, TS2_UI_LEFT },
    { 0x00089836, TS2_UI_LEFT }, { 0x000899C5, TS2_UI_LEFT },
    { 0x000F0415, TS2_UI_LEFT },
    /* Right edge: the purple glow. */
    { 0x000889D2, TS2_UI_RIGHT },
    /* Kept in proportion: panels, their glow and selection bar, menu
     * items, the title logo, the level name, the loading picture. The glow
     * (000EF824) is the panel's shadow as well as its rays, so it stays
     * with the panel; on the story screens, where the panel is at the
     * right, its rays end at the old edge. */
    { 0x000EF824, TS2_UI_CENTRE }, { 0x000EF43A, TS2_UI_CENTRE },
    { 0x000EEF97, TS2_UI_CENTRE }, { 0x000F0106, TS2_UI_CENTRE },
    { 0x000EE789, TS2_UI_CENTRE }, { 0x000EE804, TS2_UI_CENTRE },
    { 0x000EE7E8, TS2_UI_CENTRE }, { 0x000EE7C8, TS2_UI_CENTRE },
    { 0x000EE7A4, TS2_UI_CENTRE }, { 0x000EEA4D, TS2_UI_CENTRE },
    { 0x000F198A, TS2_UI_CENTRE }, { 0x000F1A16, TS2_UI_CENTRE },
    { 0x00088FD3, TS2_UI_CENTRE }, { 0x000890BB, TS2_UI_CENTRE },
    { 0x000EFE57, TS2_UI_CENTRE }, { 0x00089D55, TS2_UI_CENTRE },
    { 0x001A213B, TS2_UI_CENTRE }, { 0x00089606, TS2_UI_CENTRE },

    /* Arcade screens: the hex backdrop, the level list's pictures, the
     * character select (portraits, name, stats, the picture of the one
     * chosen), the panel's corners and scroll arrow, and the row of
     * player figures at the bottom right, opposite the button hints. */
    { 0x000A5085, TS2_UI_STRETCH },
    { 0x0008A402, TS2_UI_CENTRE }, { 0x0008F837, TS2_UI_CENTRE },
    { 0x0008F9B5, TS2_UI_CENTRE }, { 0x0008FA26, TS2_UI_CENTRE },
    { 0x0008FC23, TS2_UI_CENTRE }, { 0x001B747A, TS2_UI_CENTRE },
    { 0x001B74C3, TS2_UI_CENTRE }, { 0x001B74FF, TS2_UI_CENTRE },
    { 0x000EE82A, TS2_UI_CENTRE }, { 0x000EE846, TS2_UI_CENTRE },
    { 0x000F065F, TS2_UI_CENTRE },
    { 0x0008E98D, TS2_UI_RIGHT },

    /* In-game HUD, from an Arcade match: the rank badge in the top left
     * corner, the radar in the top right, each hand's ammo at its own
     * bottom corner (one piece of code draws both, hence SIDE), the kill
     * message and the crosshair in the middle. The health and armour arcs
     * are one ellipse framing the view, so it spans the picture. */
    { 0x000BCF3E, TS2_UI_LEFT },   { 0x000BCFAE, TS2_UI_LEFT },
    { 0x000BD129, TS2_UI_LEFT },
    { 0x000BFDBE, TS2_UI_RIGHT },  { 0x000BFFD4, TS2_UI_RIGHT },
    { 0x000C0033, TS2_UI_RIGHT },  { 0x000C0274, TS2_UI_RIGHT },
    { 0x000C0324, TS2_UI_RIGHT },  { 0x000C043F, TS2_UI_RIGHT },
    { 0x000BE66C, TS2_UI_SIDE },   { 0x000BEE57, TS2_UI_SIDE },
    /* The dark backing drawn under each ammo number, from its own call
     * site: left to the width guess it stayed in the 4:3 layout, beside
     * the bars, while the number went to the corner. */
    { 0x000BE63F, TS2_UI_SIDE },
    { 0x000BC31C, TS2_UI_CENTRE }, { 0x00058670, TS2_UI_CENTRE },
    { 0x000C933F, TS2_UI_STRETCH },
    /* Sprites the game places in the world and projects to the screen
     * itself (the brazier's flame, muzzle flashes): they were projected
     * through the widened camera, so they are already where the 3D is and
     * squeezing them would pull them off it. */
    { 0x001C021F, TS2_UI_STRETCH }, { 0x001BEBBE, TS2_UI_STRETCH },
    { 0x001BEBF4, TS2_UI_STRETCH }, { 0x001BED57, TS2_UI_STRETCH },
    /* The handheld's map. It is drawn at the start of the frame into a
     * corner of the back buffer (x 128 on, scissored to 128..309 by
     * 0..181), copied out of it with CopyRects into the 128x128 texture the
     * handheld's screen shows, and the screen is then cleared for the
     * level. Whatever is drawn there has to stay at its own pixels, or
     * widescreen's squeeze moves it out of the corner that is copied. */
    { 0x000E6576, TS2_UI_STRETCH }, { 0x000E507E, TS2_UI_STRETCH },
    { 0x000E5517, TS2_UI_STRETCH }, { 0x000E55E5, TS2_UI_STRETCH },
    { 0x000E4888, TS2_UI_STRETCH }, { 0x000E4911, TS2_UI_STRETCH },
    { 0x000E57F5, TS2_UI_STRETCH }, { 0x000E681C, TS2_UI_STRETCH },
    /* Pause menu (in-game Start): the ring of health and armour arcs
     * (sub_000D1E30, every page, through the same arc helper as the HUD's
     * 000C933F) and the dark cap across its top. Left to the width guess,
     * a piece of the ring the engine's batch cut off at less than 75% of
     * the width -- the cut point moves frame to frame as the batch fills --
     * was squeezed for that frame, and the arc flickered inward. */
    { 0x000D1EEF, TS2_UI_STRETCH },
    { 0x000CDAF0, TS2_UI_STRETCH }, { 0x000CDB16, TS2_UI_STRETCH },
    /* Its backing: the dim, letterbox bars and rules, the blue backdrop.
     * Always full width, so the guess got them right; set so they stay
     * right under RECOMP_WIDESCREEN_2D=centre too. */
    { 0x000CCB7F, TS2_UI_STRETCH }, { 0x000CCBA3, TS2_UI_STRETCH },
    { 0x000CCBC7, TS2_UI_STRETCH }, { 0x000CCBF5, TS2_UI_STRETCH },
    { 0x000CCC20, TS2_UI_STRETCH }, { 0x000CCAEE, TS2_UI_STRETCH },
    { 0, TS2_UI_AUTO }
};

/* VR (src/recomp_manual.c, "TimeSplitters 2 in VR"): 2D not drawn at all in
 * VR, from the HUD and world-sprite rows of k_ts2_ui_places above. The first is the crosshair, the one CENTRE site of the in-game
 * HUD outside the HUD's own code (its neighbour in the table, in that code,
 * is taken to be the kill message): to be confirmed in the headset. The
 * rest are the sprites the game projects to the screen itself (flames,
 * muzzle flashes), which in stereo would lie flat on the view until they
 * are drawn again for each eye. */
const uint32_t k_ts2_vr_hidden[] = {
    0x00058670, 0x001C021F, 0x001BEBBE, 0x001BEBF4, 0x001BED57,
    0
};
const uint32_t k_ts2_vr_reticle[] = { 0 };     /* the aim reticle: not found in this release */
/* The script call that shows a camera's view on the HUD, and the steam
 * descriptor (RECOMP_TS2_VR_REMOTE_TEST): not found in this release. The
 * camera-draw hook (USA sub_00033220) is not attached here either. */
void (*const k_ts2_remote_view)(void) = 0;
const uint32_t k_ts2_remote_desc = 0;
/* A camera view turned by the pointer: only its PC test needs addresses
 * (USA's sub_00030640 and the script's record table); not found here. */
const Ts2CamView k_ts2_cam_view = { 0, 0, 0 };
/* The pause menu's face buttons drawn the right way up
 * (ts2_pad_buttons_upright): not found in this release (USA: the return
 * from sub_001B75A0 in sub_000AA360, 0x000AA421). */
const uint32_t k_ts2_pad_atlas_site = 0;
/* The Story randomizer: not found in this release (USA's level table,
 * weapon sets and character lists, and its level load). */
const Ts2Rando k_ts2_rando = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
/* Its SUPPLIES and MUSIC: not found here either (USA's music rows, amount
 * table and armour shares). */
const Ts2RandoSupplies k_ts2_rando_supplies = { 0, 0, 0 };
/* The MapMaker randomizer: not found in this release (USA's tile catalogue
 * and save image); its tab is not shown. */
const Ts2MapGen k_ts2_mapgen = { 0, 0, { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 }, 0, 0, 0 };
/* The cheats: not found in this release (USA's masks); its tab is not shown. */
const Ts2Cheats k_ts2_cheats = { 0, 0 };
/* The network game's flag: not found in this release (USA's 0x0039A798);
 * the card's own traffic says whether one is on (xbox_NetGameActive). */
const Ts2Net k_ts2_net = { 0 };
/* Every character's arms record by slot (USA's 0x00356668): not found in
 * this release; the drone log follows spawns only. */
const uint32_t k_ts2_arms_pool[3] = { 0, 0, 0 };
/* The OPTIONS page: not found in this release (USA's settings, profiles and
 * menu items); its tab is not shown and the game's own screens stay. */
const Ts2Options k_ts2_options = { { 0 }, { 0 }, 0, 0, 0, 0, 0, 0, 0, 0, { 0 }, 0, 0, 0 };

/* VR: HUD the table spans across the picture (STRETCH), shown on the HUD
 * panel instead: the health and armour arcs. */
const uint32_t k_ts2_vr_hud[] = {
    0x000C933F,
    0
};

/* VR: the glows of lights (recomp_manual.c, k_ts2_vr_glow). Not found in
 * this release yet: USA 0x001C79F7 and 0x001C7A54 (each release's code
 * moves by a different amount, so they are not carried over). */
const uint32_t k_ts2_vr_glow[] = {
    0
};
/* VR: the menu pointer (k_ts2_vr_menu): the highlight bar and its items'
 * text. USA's 000EFCD6 and 000F15E6 moved as their neighbours in
 * k_ts2_ui_places above are (+0x430: 000EFA27 -> 000EFE57, 000F155A ->
 * 000F198A); not yet seen drawing in this release. */
const uint32_t k_ts2_vr_menu[] = {
    0x000F0106, 0x000F1A16,
    0
};

/* VR: MapMaker's cursor (ts2_vr_cursor_move): not found in this release
 * yet (USA: 0x004AE668, 0x00483F28, moved by sub_00086E80), so it keeps the
 * stick. */
const uint32_t k_ts2_vr_cursor[] = { 0, 0, 0 };

/* VR: punching (ts2_vr_fists): not found in this release yet (USA:
 * sub_000AE6F0, its query returning to 0x000AEE8A). */
const uint32_t k_ts2_vr_fists[] = { 0, 0, 0, 0 };
/* VR: hitting with the gun in hand: not found in this release yet (USA:
 * fists_update's hit, after its sweep at 0x000AEBBB). */
void (*const k_ts2_vr_melee_fn[])(void) = { 0, 0, 0, 0, 0, 0 };
void (*const k_ts2_vr_room_step)(void) = 0;
void (*const k_ts2_vr_ray_cast)(void) = 0;  /* OUTDOOR LIGHTS OUT: not found in this release (USA: sub_00020160) */
const uint32_t k_ts2_vr_melee[] = { 0, 0, 0, 0, 0 };
const uint32_t k_ts2_vr_crouch[] = { 0, 0 };
const uint32_t k_ts2_vr_haptics[] = { 0, 0 };
const uint32_t k_ts2_snow[] = { 0 };       /* SNOW: not found in this release */

/* VR: GUN SWAY off: the roll's constant not found in this release yet (USA
 * 0x0021FF48); the bob and the tilt are still taken out. */
const uint32_t k_ts2_vr_sway[] = { 0 };

/* VR: the lights drawn as geometry: not found in this release yet (USA:
 * sub_001C7920, site 001C7EFF), so its own glows are drawn. */
const uint32_t k_ts2_vr_lights[] = { 0, 0 };
/* VR: a security camera's view (k_ts2_vr_seccam). Not found in this
 * release yet: USA's are in sub_000C2180. */
/* VR: scenes kept in the player's view (k_ts2_scene). Not found in this
 * release: off. */
const Ts2Scene k_ts2_scene = { 0 };

const uint32_t k_ts2_vr_seccam[] = {
    0
};
/* VR research hooks: not found in this release yet (src/recomp_manual.c,
 * docs/vr/ts2-game-hooks.md has the USA addresses). */
const Ts2Vr k_ts2_vr = { 0 };

/* VR: the death camera's skip query (ts2_vr_dead_skip): not found in this release. */
const uint32_t k_ts2_dead_skip = 0;
/* ... nor the game type it reads (the respawn hold-off): off here. */
const uint32_t k_ts2_dead_mode = 0;
/* VR: the level's end screen (ts2_vr_level_end_screen): not found in this release. */
const uint32_t k_ts2_level_end[3] = { 0, 0, 0 };
/* The screen effects (ts2_fade_trace): not found in this release. */
const uint32_t k_ts2_screen_fx[4] = { 0, 0, 0, 0 };
const uint32_t k_ts2_mode_bits = 0;
/* The menus' header logo's call to the quad drawer (ts2_ui_logo_quad): not
 * found in this release, so the header's logo is drawn as the game does. */
const uint32_t k_ts2_menu_logo_site = 0;
/* VR: the player's own sounds at the head and the gun (ts2_own_sound_start): the sound
 * slots not found in this release, so its sounds are left as they are. */
const uint32_t k_ts2_sound_slots[3] = { 0, 0, 0 };
/* VR: the echo room by room (ts2_room_echo_frame): the level's room table
 * not found in this release, so each level keeps its one echo. */
const uint32_t k_ts2_room_table[2] = { 0, 0 };
/* VR: sounds heard through walls (ts2_sound_occlusion): the room count and
 * the ray cast's hit records not found in this release, so it is off. */
const uint32_t k_ts2_sound_occlusion[3] = { 0, 0, 0 };

/* Texts in each language's string table (the five tables laid end to end;
 * ts2_vr_quest_text reads no further). */
const int k_ts2_text_count = 2770;
