/*
 * audio_hrtf.h -- measured ears for the head model (audio_output.h,
 * RecompAudioEars.measured).
 *
 * A set of head-related impulse responses, one pair (left ear, right ear)
 * for each direction it was measured from, made minimum-phase and cut to
 * RECOMP_HRTF_TAPS: the delay between the ears is taken out of them and put
 * back by the head model's own (Woodworth's), so two neighbouring
 * measurements can be blended sample by sample. The set itself is
 * audio_hrtf_data.c, written by tools/hrtf/make_hrtf_table.py from the
 * measurements; where it came from, and on what terms, is at its top.
 */
#ifndef XBOXRECOMP_AUDIO_HRTF_H
#define XBOXRECOMP_AUDIO_HRTF_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RECOMP_HRTF_TAPS 64u

typedef struct RecompHrtf RecompHrtf;

/* Whether this build has a set at all. */
int recomp_hrtf_present(void);

/* The set at a voice's rate: the measured one where the rate is within 2%
 * of its own, else one resampled to it, made the first time it is asked
 * for and kept. NULL when there is no set. Never call it from SDL's audio
 * thread: the first call for a rate takes a few milliseconds. */
const RecompHrtf *recomp_hrtf_at(uint32_t rate);

/* Each ear's filter for a sound from `dir` (a unit vector from the head: x
 * right, y up, z ahead): the four measurements round it, blended by how near
 * each is. Above or below the measured range, the nearest ring. */
void recomp_hrtf_filters(const RecompHrtf *set, const float dir[3],
                         float left[RECOMP_HRTF_TAPS], float right[RECOMP_HRTF_TAPS]);

/* Where the set came from, for the log. */
const char *recomp_hrtf_source(void);

#ifdef __cplusplus
}
#endif

#endif
