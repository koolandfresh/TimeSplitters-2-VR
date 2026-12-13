/*
 * audio_ears.h -- measured ears (audio_output.h, RecompAudioEars) placed
 * from where a sound is relative to the head. Shared by the two places that
 * place them: hle_dsound_3d.c, when a voice's mix is worked out from the
 * title's 3D settings, and audio_output_sdl.c, which places a 3D voice
 * again by the head's newest pose as the device takes its sound.
 */
#ifndef XBOXRECOMP_AUDIO_EARS_H
#define XBOXRECOMP_AUDIO_EARS_H

#include <math.h>
#include "audio_output.h"

/* Within RECOMP_EAR_NEAR_OUT of the head's middle the model fades out, to
 * none at all at RECOMP_EAR_NEAR_IN: a sound that close has no side
 * (hle_dsound_3d.c, head_model). Metres. */
#define RECOMP_EAR_NEAR_IN  0.15f
#define RECOMP_EAR_NEAR_OUT 0.5f

/* The measured ears for a sound from (x, y, z) -- a unit vector in the
 * listener's frame, x right, y up, z ahead -- `metres` from the head, with
 * the ears turned about the facing direction by `roll` (radians, + with the
 * right ear up). Each ear's delay is Woodworth's extra way round a head of
 * RECOMP_EAR_HEAD_RADIUS; the measured filters carry the shadow, the level
 * and the rear, so those are left flat. */
static inline void recomp_ears_measured(RecompAudioEars *ears, float x, float y, float z,
                                        float metres, float roll)
{
    float across = x * cosf(roll) + y * sinf(roll);      /* along the line from left ear to right */
    float up = y * cosf(roll) - x * sinf(roll);          /* along the head's own up */
    float round = (metres - RECOMP_EAR_NEAR_IN) / (RECOMP_EAR_NEAR_OUT - RECOMP_EAR_NEAR_IN);
    float n = sqrtf(across * across + up * up + z * z);
    int e;

    if (!(round > 0.0f)) round = 0.0f;
    if (round > 1.0f) round = 1.0f;
    for (e = 0; e < 2; e++) {                             /* 0 the left ear, 1 the right */
        float c = e ? across : -across, theta, path;
        if (c > 1.0f) c = 1.0f;
        if (c < -1.0f) c = -1.0f;
        theta = acosf(c);
        path = theta < 1.5707963f ? 1.0f - c : 1.0f + theta - 1.5707963f;
        ears->delay[e] = round * path * RECOMP_EAR_HEAD_RADIUS / RECOMP_EAR_SOUND_SPEED;
        ears->shadow[e] = 1.0f;
    }
    ears->rear = 0.0f;
    ears->on = 1;
    ears->measured = 1;
    ears->dir[0] = n > 0.0f ? across / n : 0.0f;
    ears->dir[1] = n > 0.0f ? up / n : 0.0f;
    ears->dir[2] = n > 0.0f ? z / n : 1.0f;
    ears->round = round;
}

#endif
