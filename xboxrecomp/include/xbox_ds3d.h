/*
 * xbox_ds3d.h -- what a title can tell the toolkit's DirectSound 3D about
 * its world (src/hle/hle_dsound_3d.c).
 *
 * Occlusion. The console never knew what stood between a sound and the
 * listener: a gun fired in the next room was as bright and as loud as one
 * in the same room at the same distance. A title that can answer that
 * question about its own world (a ray through its collision, a room graph)
 * registers a function, and 3D voices heard through the head model (VR's
 * 3D sound) are muffled and quietened behind walls by its answer.
 *
 * The function returns how much is between the listener and a sound: 0
 * clear, 1 fully behind solid walls (values between are partial: a thin
 * wall, a doorway's edge). `source` and `listener` are in the title's own
 * DS3D world space, exactly as it gave them to SetPosition and to the
 * listener (IDirectSound_SetPosition), including any deferred settings not
 * yet committed.
 *
 * When and where it is called:
 *   - only on a guest thread, from inside the DirectSound 3D calls the title
 *     already makes (a voice's SetPosition or SetAllParameters, the
 *     listener's SetPosition or SetAllParameters, CommitDeferredSettings),
 *     after the title's own body has run. Never from the audio device's
 *     thread or any other host thread, so the function may run the title's
 *     own lifted code. The guest registers are saved round the call and put
 *     back afterwards, so the DirectSound call returns what it would have;
 *   - with none of the toolkit's locks held, so the function may call
 *     DirectSound itself (it is not called again from inside itself);
 *   - at most about ten times a second for one voice, and at most eight
 *     times in all in any 16 ms;
 *   - only for 3D voices in world space: not for 2D voices, head-relative
 *     ones (DS3DMODE_HEADRELATIVE) or disabled ones, not for voices whose
 *     level is already below about -48 dB, and only while the head model is
 *     on (VR's 3D sound) and the native audio path is in use.
 *
 * The answer is smoothed toward over about 200 ms per voice, so it need not
 * be smooth itself. RECOMP_DS3D_OCCLUSION=0 turns it off for comparison.
 * Without a function registered nothing is called and every voice is heard
 * exactly as it would be without this file. NULL unregisters; voices then
 * glide back to clear.
 */
#ifndef XBOX_DS3D_H
#define XBOX_DS3D_H

#ifdef __cplusplus
extern "C" {
#endif

/* Returns how much is between the listener and a sound: 0 clear, 1 fully behind solid walls. */
typedef float (*XboxDs3dOcclusionFn)(const float source[3], const float listener[3]);
void xbox_ds3d_set_occlusion_fn(XboxDs3dOcclusionFn fn);

#ifdef __cplusplus
}
#endif

#endif
