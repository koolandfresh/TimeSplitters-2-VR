/*
 * vr_engine.h -- where the rest of the toolkit reaches src/vr.
 *
 *   src/d3d/d3d8_device.c   xbox_vr_prepare_device, before the renderer's
 *                           device is made: a headset's runtime makes it
 *   src/hle/hle_d3d8_interp.c  xbox_vr_title_frame, after each Swap; the
 *                           frame's draws are kept for the eyes while VR is on
 *   src/hle/input_host.c    xbox_vr_pad_merge, the controllers on port 0
 *   src/hle/hle_input.c     xbox_vr_rumble, the title's rumble as haptics
 *   src/host/android_main.c xbox_vr_android_early, before the title starts
 */
#ifndef VR_ENGINE_H
#define VR_ENGINE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Non-zero when the renderer's device will be made by an XR runtime. */
int  xbox_vr_prepare_device(void);
/* The runtime's device could not be made: VR is off for this run. */
void xbox_vr_device_failed(void);
void xbox_vr_title_frame(int frame_whole);
void xbox_vr_pad_merge(uint16_t *buttons, uint8_t analog[8], int16_t sticks[4]);
void xbox_vr_rumble(unsigned port, uint16_t left, uint16_t right);
/* Android: decide whether this run is a VR one and set the renderer's
 * defaults for it (no window frame cap, no widescreen, the eyes' scale). */
void xbox_vr_android_early(void *jni_env, void *activity);
/* Where the game was, for a crash's report: "level 34 (Notre Dame)", or
 * "no level yet". Reads only what is kept; safe in a signal handler as far
 * as snprintf is. */
void xbox_vr_crash_where(char *out, size_t n);
int  xbox_vr_enabled(void);
int  xbox_vr_active(void);

/* ── single pass (src/d3d/d3d8_device.c, d3d8_vr_eyes.h) ──
 *
 * Non-zero when the title's own frame draws both eyes (multiview) rather
 * than being drawn again for each: a VR run whose device draws multiview,
 * unless vr_single_pass is 0. Known once the renderer's device is made; the
 * scene is then a two-layer image for the whole run. */
int  xbox_vr_single_pass(void);
/* Non-zero while the draws now being made go to the eyes in stereo: single
 * pass, a running session, stereo mode and the eyes located. */
int  xbox_vr_eyes_now(void);
/* At the title's present, before the scene's pass ends (src/d3d/
 * d3d8_device.c, present_resolve): the laser sight's beams drawn into it,
 * `rtv` and `dsv` the scene's colour and depth as its draws bind them, w x
 * h the part drawn into. Called every title frame; with no targets when the
 * scene cannot take them, and the beams are drawn onto the headset's images
 * afterwards, as before. */
struct RhiView;
void xbox_vr_scene_laser(struct RhiView *rtv, struct RhiView *dsv, unsigned w, unsigned h);

/* What a draw is, to its eyes. */
enum {
    VR_EYES_WORLD = 0,          /* 3D through the title's projection (the gun found by its near plane) */
    VR_EYES_GUN_LEFT,           /* the title's gun draws (XBOX_VR_TAG_GUN_*): onto that hand */
    VR_EYES_GUN_RIGHT,
    VR_EYES_HUD,                /* the title's 2D HUD pieces: a plane fixed to the head */
    VR_EYES_GLOW,               /* a sprite the title projected with no depth (XBOX_D3D8_2D_GLOW):
                                 * along its ray, at the menu's glow distance */
    VR_EYES_GUN_2D_LEFT,        /* a sprite the title projected itself, with depth, while drawing
                                 * a gun (XBOX_VR_TAG_GUN_*: a muzzle flash): back through the */
    VR_EYES_GUN_2D_RIGHT,       /* world projection, then onto that hand as the gun is */
    VR_EYES_WORLD_2D,           /* a sprite the title projected to the screen itself, depth
                                   tested against the world: back through this frame's world
                                   projection (proj_rows unused) */
    VR_EYES_HAZE,               /* a heat haze: each vertex along its own ray to a plane facing
                                   the eyes (the menu's glow distance) */
    VR_EYES_GUN_HUD_LEFT,       /* the title's HUD 2D for that hand's gun (XBOX_D3D8_2D_GUN_*): */
    VR_EYES_GUN_HUD_RIGHT,      /* on a small plane at the gun, facing the head (xbox_vr_set_gun_hud) */
    VR_EYES_WRIST_HUD_A,        /* the title's HUD 2D for the off hand's wrist (XBOX_D3D8_2D_WRIST_*): */
    VR_EYES_WRIST_HUD_B         /* on a small plane at the wrist, facing the head (xbox_vr_set_wrist_hud) */
};
/* The HUD kinds drawn on a hand: their 2D is in the title's screen pixels. */
#define VR_EYES_ON_HAND(k) ((k) >= VR_EYES_GUN_HUD_LEFT && (k) <= VR_EYES_WRIST_HUD_B)
/* The title's screen size in its pixels, for the gun HUD's mapping (told
 * as each such draw is put into the eyes). */
void vr_core_set_gun_hud_screen(float w, float h);
/* The two eyes' clip matrices for a draw (rows: out[0..15] the left eye,
 * out[16..31] the right, each row a dp4 with the draw's clip position).
 * proj_rows: the projection the draw goes through as uploaded (four rows),
 * NULL for the HUD; mv_rows: its first model-view (four rows), or NULL when
 * it reads none -- a gun's root. 0 when the draw is to be left as it is
 * (not stereo now, or nothing to go on). */
int  vr_core_eye_clip(const float *proj_rows, int kind, const float *mv_rows, float out[48]);
/* 1 when the scene has a third layer for a gun's scope (vr_scope, on unless
 * set 0): read once, when the device is made. */
int  xbox_vr_scope_layer(void);
/* The VR menu's TESTS page: 2D the title placed nowhere goes on the HUD's
 * plane in stereo (1) or stays flat on the view (0). */
int  vr_core_loose_2d(void);
/* A glow the title drew with no depth test (VR_EYES_GLOW), at its light's
 * depth: tested against each eye's depth (no depth written), so what stands
 * in front of the light hides it in that eye. RECOMP_VR_GLOW_DEPTH_TEST /
 * vr_glow_depth_test, on unless 0; read once. */
int  vr_core_glow_ztest(void);
/* The VR menu's HIDE GUN PIECE test: called for each 3D draw of a hand's
 * gun (in draw order); 1 when this one is to be left out. Logs what the
 * hidden one is, once per choice. */
int  vr_core_gun_piece_hidden(int hand, unsigned prog, unsigned count);
/* The VR menu's LIGHT GLOWS: 0 leaves the glows of lights out. */
int  vr_core_glows_on(void);
/* The middle of the next VR_EYES_GLOW draw, in the title's screen (-1..1, y up). */
/* The part of the scope's layer its view is drawn in, each way, from the
 * top-left corner (d3d8_vr_eyes.h). */
double vr_core_scope_rect(void);
void vr_core_set_sprite_mid(float x, float y);
/* Whether the title has said the sprites drawn now under a gun's tag belong
 * at its muzzle (xbox_vr_set_gun_sprites_at_muzzle): VR_EYES_GUN_2D_* with
 * the middle set, whatever their depth. */
int  vr_core_gun_sprites_at_muzzle(void);
/* ... and its depth (its clip z / w), for a sprite at the title's own gun's
 * muzzle (VR_EYES_WORLD_2D), which goes with the gun. */
void vr_core_set_sprite_z(double z);
/* ... and the batch's whole extent: on the title's screen (-1..1, y up) and
 * its nearest and farthest depths (clip z / w). A batch is a muzzle flash
 * only if all of it is at the muzzle, not just its middle. */
void vr_core_set_sprite_box(float x0, float y0, float x1, float y1, double z0, double z1);
/* The next vr_core_eye_clip's draw's own slice of depth: past the screen
 * transform its z is a times its projection's z / w, plus b (the identity
 * and own 0 when it has none of its own). Kept with the projection a world
 * draw leaves as the reference; a sprite put back in the world
 * (VR_EYES_WORLD_2D) from a slice other than that one is put back from its
 * own, and drawn in it. For that call only. */
void vr_core_set_draw_depth(float a, float b, int own);
/* The menu pointer (xbox_vr_set_menu_tags): its tags (0 highlight, 1
 * items; 0 when none), each draw of one measured in the title's pixels,
 * and the end of a frame, the title's screen being w x h. */
uint32_t vr_core_menu_tag(int which);
void vr_core_menu_note(int which, float x0, float y0, float x1, float y1);
void vr_core_menu_frame(float w, float h);
/* Changes whenever the result of vr_core_eye_clip may have, for the same
 * arguments: a caller may keep its last matrices until it does. */
unsigned vr_core_eye_generation(void);
/* The world's draws that asked for their eyes' matrices, how many were
 * answered with ones kept from an earlier draw, and (RECOMP_VR_EYE_MEMO=
 * check) how many of those differed from the ones worked out. */
void vr_core_eye_memo_stats(unsigned long *asked, unsigned long *kept, unsigned long *wrong);
/* src/d3d/rhi_thread.c: whether a render thread is wanted, said before the
 * renderer's device is made (else the title's own setting decides); and
 * whether one is running. */
void rhi_thread_want(int on);
int  rhi_thread_on(void);
/* For its test: 0 each draw's worked out, 1 kept ones answered, 2 both and compared. */
void vr_core_eye_memo_set(int mode);

/* ── the HUD's own layer (vr_core.c, "the HUD's own layer") ──
 *
 * The title's HUD drawn into an image of its own rather than into the eyes'
 * pictures, a part of it for each piece, which the runtime shows as quads
 * in front of the eyes: the compositor puts them in place for every
 * headset frame, so the HUD stays sharp however the eyes' pictures are
 * reprojected, scaled or foveated. */
enum {
    VR_HUD_PIECE_HEAD,          /* the HUD ahead (VR_EYES_HUD): fixed to the head */
    VR_HUD_PIECE_WRIST_A,       /* VR_EYES_WRIST_HUD_A, _B: on the wrist */
    VR_HUD_PIECE_WRIST_B,
    VR_HUD_PIECE_GUN_LEFT,      /* VR_EYES_GUN_HUD_LEFT, _RIGHT: beside that hand's gun */
    VR_HUD_PIECE_GUN_RIGHT,
    VR_HUD_PIECES
};
#define VR_HUD_LAYER_W 2048
#define VR_HUD_LAYER_H 1024
/* For a draw put into the eyes as `kind`: its piece of the layer, the
 * matrix (four rows) from the draw's clip position to the piece's, the
 * viewport (x, y, w, h, the layer's pixels) that puts the piece in its part
 * of the image, the title's pixel moved px_off of itself as the device
 * moves it, and the part itself (x, y, w, h); -1 when the draw is not for
 * the layer (HUD DRAWN in the scene, not a HUD kind, not stereo now). */
int  vr_core_hud_layer_draw(int kind, float px_off, float k[16], float vp[4], int part[4]);

#ifdef __cplusplus
}
#endif

#endif
