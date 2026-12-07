# Light glows in VR

## The fix: VR's own lights

The game's glows are flat sprites it projects to the screen itself, and
putting them back into the world for each eye never held: on the lamp up
close, then following the head once the player moved away. So in VR the
game's are not drawn at all, and the lights are drawn again as geometry.

- Each light the game queues for a glow (`add_glow`, sub_001C7DA0, from
  the light code sub_001299F0) is kept instead: its point in the world (the
  caller's frame +0x58), its colour (the light's +0x8C, 0xRRGGBBnn, 0x80
  full) and its size, the game's sprite size at full brightness turned into
  a radius in the world at the light's distance, drawn at three times that.
- After the game's glow drawer (sub_001C7920, after the scene) the toolkit
  draws them (`xbox_D3D8DrawGlows`, `xboxrecomp/src/hle/hle_d3d8_glows.c`):
  a camera-facing fan per light, bright in the middle and black at the rim,
  added to the picture, through the game's view (rebuilt from camera
  +0x20C's x, y and w columns; its z column is in depth-buffer units) and
  the world's projection (c60), so each eye gets it as it gets the world,
  depth-tested and writing no depth.
- The light test's points (site 001C7EFF in sub_001C7EB0) are not drawn,
  and every light test is answered as all seen (twenty points), so the game
  queues every light in range and the depth test does the hiding.
- VR menu, PERFORMANCE: LIGHTS VR (default) or GAME. Only in stereo and
  with LIGHT GLOWS on. USA only; PAL's addresses are zero (its own glows).
- PC check without a headset: `RECOMP_TS2_VR_OWN_LIGHTS_TEST=1` (with
  `RECOMP_HLE_D3D8_GLOWS_NODEPTH=1` to see them through walls,
  `RECOMP_HLE_D3D8_GLOWS_LOG=n` for each glow's place on screen). In
  Chicago the glow sits on the ceiling lamp, depth test on.

In the headset: every light in its place. Left: glows cut off straight
where they met a wall or ceiling (a flat disc through the surface).

## Soft glows and pools of light

The renderer now draws the lights itself in one pass that reads the depth
(`xboxrecomp/src/d3d/d3d8_lights.c`, used by `xbox_D3D8DrawGlows` wherever it
can, the old plain glows otherwise):

- **Soft glows.** Each glow fades out by how near the scene is behind it
  (soft particles), so beside a wall or a ceiling it fades into it instead
  of being cut along it. Pulled half its radius towards the eye so the
  lamp's own shade does not fade its middle.
- **Pools of light** (VR menu, PERFORMANCE: LIGHT POOLS, on). Around each
  light, every pixel within its glow radius (at most 4 units) is worked
  back into the world from the depth, its facing from how that point
  changes across the screen, and lit: 0.35 of the light screened onto the
  picture (dst + light (1 - dst), so dark surfaces are lit and bright ones
  never go past white), falling off to nothing at the edge, brighter where
  the surface faces the light. No shadows: a light can show on the far side
  of a thin wall within its range.
- **Brightness** (fixed after the first headset test, where Siberia and
  the Robot Factory washed out white and NeoTokyo's lights bloomed far too
  much): each light is drawn at the game's own brightness for it (the
  colour's low byte, which fades far floodlights to 7-36%), a glow falls off
  as (1 - r) squared, and a glow fades while the eye is within twice its
  radius. The pools were multiplied and added, over 2.5 times a radius that
  is 8 units for Siberia's floodlights: whole rooms lit white.
- Each eye uses its own matrix (the title's view and projection carried into
  the eye by `vr_core_eye_clip`) and its own layer of the depth, in the
  single multiview pass.
- Cost: the pass unbinds the depth to read it, which on the Quest's tiled GPU
  stores and reloads the eye images once a frame while lights are in view.
  Not yet measured in the headset.
- PC check: `RECOMP_TS2_VR_OWN_LIGHTS_TEST=1 RECOMP_HLE_D3D8_LIGHT_POOLS=1`;
  `RECOMP_HLE_D3D8_POOL_RANGE`, `_POOL_MAX`, `_POOL_STRENGTH` tune it,
  `RECOMP_HLE_D3D8_LIGHTS=0` goes back to the plain glows. On the flat screen
  the game's own gun is drawn with a nearer projection, so the pools light it
  wrongly there; in VR the gun is drawn at the hand through the eye's own
  projection. Seen on Chicago's ceiling lamp: the glow soft at the ceiling,
  the wall and walkway beside it lit.

Not yet seen in the headset, and the Vulkan shaders are compiled on the
device (if they fail to build, the plain glows are drawn). If a glow is too
big, small or dim, the size is `1.5f * px` in `ts2_vr_own_keep`
(`src/recomp_manual.c`) and the middle's brightness in `ps_glow`.

## Enhanced lighting: what can be added

The pass above can light any point in the world for a frame, so lights that
come and go can be added by finding where the game makes them:

- **Muzzle flashes (done, not yet seen in the headset).** Every shot --
  the player's and every enemy's -- goes through spawn_shot
  (USA sub_000AC650, hooked as ts2_vr_shot), which starts it from the hand
  record's or the gun's first three floats: the muzzle, in the world (for
  the player's own guns, the gun in the hand). Its first pellet leaves a
  warm light there (1, 0.72, 0.40) for four frames, fading (1, 0.65, 0.35,
  0.12), lighting what is within 4 units at 2.5 times the pools' strength,
  with no glow of its own (the game draws its flash's sprite). Needs LIGHTS
  VR and LIGHT POOLS. Seen on the PC (Siberia, the sniper rifle): the snow
  and the tunnel wall round the muzzle warmer in the shot's frame, gone in
  three. The light record (XboxD3D8Glow) now has `glow` (how much of its
  glow is drawn), `pool` (its own range) and `pool_gain`.
- **Explosions (next).** Not found yet: whether a grenade, a rocket or a
  barrel adds a record to the game's light list (which the lamps' code,
  sub_001299F0, already reaches -- then it would glow and light already) or
  is particles only. Found with a run that blows something up and the
  light list logged; then a light at its centre, larger (6-8 units) and
  longer (about half a second), orange.
- **Fire, sparks and other effects**: the same way, once each one's spawn
  is found.
- **Screen-space shadows (done, not yet seen in the headset).** In the
  pool's shader, from each lit point towards its light: twelve steps,
  each put into that eye's view and set against the scene's depth there;
  something nearer than the step by more than 4 cm and less than 0.6 units
  is in the way. Only what the eye sees casts, the shadows are short, and a
  pool no longer lights the far side of something in front of it. VR menu,
  PERFORMANCE: LIGHT SHADOWS (on, with LIGHT POOLS). PC check:
  RECOMP_HLE_D3D8_LIGHT_SHADOWS=1, or 2 to paint shadowed points red (Chicago:
  the ceiling lamp's shade keeps the wall behind it dark, the walkway below
  stays lit).
- **Ambient occlusion (done, not yet seen).** A full-screen pass
  per eye before the lights: six (LOW) or ten (HIGH) points round each
  pixel's point, on the side it faces, within 0.45 units, each set against
  the scene's depth; blocked ones darken the pixel (multiplied), less the
  further in front the blocker is; turned per pixel against banding. VR
  menu, PERFORMANCE: AMBIENT OCCLUSION (LOW by default). Drawn every frame
  in stereo, lights or none (TimeSplitters 2 calls the pass whenever it is
  on). PC check: RECOMP_VR_AO_TEST=1|2 (Chicago: the column's foot, the
  wall's join with the floor and the alcove darker). Its GPU cost is to be
  read from the headset's "vulkan time a frame" lines.
- **Cost**: each light is a quad over its range; a flash is four frames.
  The GPU's headroom at 120 Hz is 4-5 ms a frame (measured in the headset).

## The assessment before it

The problem: lights in the wrong places (Chicago, NeoTokyo's train).
Seen in the headset: right when the lamps are level with the head, wrong when
looking up at them from below. In the Chicago bar the glows sat below and
inside the hanging lampshades; in the courtyard, looking up, they hung in
the sky; the lamps themselves had none. Every glow is pulled from its lamp
towards the middle of the view, more the further the lamp is from it.

## What is ruled out, and how

| Suspect | Evidence |
| --- | --- |
| The game's own glow placement | PC, flat, 60 degrees (F11 captures, Chicago courtyard and walkway): every glow on its lamp, none in the sky |
| The same at the headset's width | PC, flat, camera widened to 120 degrees (`RECOMP_TS2_VR_FORCE_CULL=1 RECOMP_TS2_VR_CULL_FOV=120`, Chicago, looking up at a ceiling lamp): the glow on the lamp |
| The glow's projection against the world's | PC: camera +0x20C's x and y scales equal c60/c61 at 60 and 120 degrees. Headset: the projection the renderer puts glows back through is the world's (x 0.4330, y 0.5774, same near plane) |
| The game camera's pitch against the head's | Headset: equal at every angle logged (the first log line had its sign reversed) |
| The light's depth | Headset: its w, its distance along the view and its w through +0x20C agree at every pitch logged (-16 to +12 degrees) |
| Matching each drawn glow to its light | Headset: every glow drawn found by where it is |
| The shrink about the glow's middle | Headset, `RECOMP_VR_GLOW_TEST=noshrink`: glows at full size, still off their lamps |
| 2D placement, squeeze, Hor+ zoom | Read: a glow's 2D is left unsqueezed, TS2 sets no vertical zoom |
| The 2D screen-space mapping (PC) | `RECOMP_VR_GLOW_PROBE=1`: program 00010000, screen-space scale 320, -240, offset 320, 240, viewport 640x480, no position map: pixels to the title's clip as assumed |
| The room pass's 8x viewport | It is put back after the pass, and the glows are queued outside it (their pixels are in 640x480) |
| Frame pacing (vr_even_frames) | Unrelated, and now off |

So: the game is right, the title-side numbers handed to the renderer are
right, and the eye transform is the same one the world is drawn with. Yet
the glows come out wrong. The fault is in the VR renderer's handling of glow
sprites, at a point not yet measured in the headset.

## Found

The lights the player sees are the points site 001C7EFF draws (in
sub_001C7EB0, the game's light test). Their depth is in the depth buffer's
units (z 1.58e7..1.67e7: the 2D program's screen-space z scale is
16777215), and the renderer's test for a sprite in the world compared that
with 0..1: they failed it, every one, went onto the HUD's plane (head-fixed,
4:3, in front) and followed the head. Shown by the per-site log
(RECOMP_D3D8_2D_TAGS, 'vr hud 673 world 0'). The test now divides by the
screen-space z scale first, so they are put in the world at their own
depth for each eye, as the lamps' flames are. Not yet seen in the headset.
The sections below were written before this was found.

## What was left

The glow is drawn with K = eye projection x eye offset x inverse(title
projection) x A, where A puts the sprite's corners at its light's depth. The
world draws use the same K without A. With A's shrink off the glow is still
wrong, so either A's depth row, or the sprite's clip position as it reaches
the shader in VR, differs from what the code assumes. A 2D draw's clip
comes from its own screen-space constants; on the PC those are as expected,
in the headset they have not been looked at.

## The next headset session (all switches in recomp_env.txt)

One session, standing below the courtyard lamps looking up, with a
screenshot from the VR menu at the same time:

- `RECOMP_VR_GLOW_PROBE=1`: each glow sprite's screen-space constants,
  viewport and raw vertices in VR (against the PC values above).
- `RECOMP_TS2_VR_TRACE=1`: "[VR] glow placed" every two seconds with the
  title projection, the left eye's K, its tangents and both pitches; and
  each glow's middle and depth.
- Then `RECOMP_VR_GLOW_TEST=plain` (no A at all) and `nodepth` (A without
  the light's depth), restarting between them.

With those, each glow's eye position can be worked out by hand and compared
with the screenshot: if the arithmetic lands on the lamp and the picture
does not, the shader's input differs from the assumption; if the arithmetic
itself misses, the matrix does.

## If it cannot be found quickly

Draw the glows ourselves: the hook already has each light's world position,
colour, radius and brightness (ts2_vr_glow_add, frame +0x58, the light record
+0x8C/+0x90). A billboard at that point, drawn through the world's own path
(the depth tested, a texture of our own), would not depend on the game's 2D
sprite at all. The game's glow sprite is then left out in stereo.

## Also found

The app's build screen starts a new build each time it is re-created (the
headset taken off and put on): three ran at once in one install, all
writing the same folder. Killed by hand; the screen needs to start one
build only.
