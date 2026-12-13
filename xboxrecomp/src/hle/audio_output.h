/*
 * audio_output.h -- host audio output for replaced DirectSound buffers.
 *
 * From doaxbv-re (https://github.com/NoRain211/doaxbv-re,
 * recomp-runtime/audio_output.h), GPL-3.0. One behaviour change: output is on
 * at full gain unless RECOMP_AUDIO_GAIN says otherwise (doaxbv-re defaults to
 * muted while it validates its decoders).
 */
#ifndef XBOXRECOMP_AUDIO_OUTPUT_H
#define XBOXRECOMP_AUDIO_OUTPUT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Initialization is attempted once per process; an unavailable device or
   shutdown leaves guest audio timing unchanged. RECOMP_AUDIO_GAIN is the host
   master gain (0..1); absent means 1, zero mutes without opening a device. */
/* The slot layout. Buffers 0..255 (hle_dsound.c), then the streams
   (hle_dsound_stream.c), then the movie (hle_xmv_play.c). As many streams as
   the MCPX has voices: Rainbow Six 3: Black Arrow keeps more than 64 open
   for a whole session and never releases one, and 16, the old count, dropped
   its guns and its vision modes. */
#define RECOMP_AUDIO_SLOT_STREAM_BASE 256u
#define RECOMP_AUDIO_STREAM_SLOTS     256u
#define RECOMP_AUDIO_SLOT_MOVIE       (RECOMP_AUDIO_SLOT_STREAM_BASE + RECOMP_AUDIO_STREAM_SLOTS)
#define RECOMP_AUDIO_VOICE_COUNT      (RECOMP_AUDIO_SLOT_MOVIE + 1u)

void recomp_audio_output_initialize(void);
void recomp_audio_output_shutdown(void);
void recomp_audio_output_reset_voice(uint32_t slot);
/* A voice whose buffer was stopped: no more sound is coming, but what was
   already submitted -- the sound due before the stop, which the voice plays a
   pre-roll late -- plays out instead of being cut mid-waveform, and the slot's
   next submission starts a new voice. On a backend that cannot drain, the
   same as reset_voice. */
void recomp_audio_output_release_voice(uint32_t slot);

/* Copies PCM before returning; never retains a guest-memory pointer.
   Slots: 0..255 for buffers, RECOMP_AUDIO_SLOT_STREAM_BASE on for streams,
   RECOMP_AUDIO_SLOT_MOVIE for a movie's sound. PCM: 1000..200000 Hz,
   mono/stereo, unsigned 8 or signed 16 bit.
   Each submission is frame-aligned and at most 160000 bytes.

   Returns 1 when the sound was taken and 0 when it was not -- a full queue,
   a device that is gone, PCM it cannot play. A caller feeding a continuous
   stream must not treat 0 as delivered: the sound it describes will never be
   heard, so it has to be offered again rather than stepped over, or the
   stream slips behind by exactly what was dropped. */
int recomp_audio_output_submit(
    uint32_t slot, const uint8_t *pcm, uint32_t bytes,
    uint32_t sample_rate, uint32_t channels, uint32_t bits_per_sample,
    int32_t volume_hundredth_db);

/* Where this slot actually is: bytes of PCM the device has played since the
   voice was created (reset_voice destroys it, so the count restarts at zero
   with the next submission), and how many submissions are still queued.
   Returns 0 when there is no voice, when output is off, or when the count
   cannot be read -- the caller must then fall back to its own clock.

   This is the device's clock, not the wall clock, and it is the one the
   listener hears: a stream whose packets complete on the wall clock drifts
   away from what is coming out of the speakers, by the device's rate error
   and by every gap the queue ever ran dry for. */
int recomp_audio_output_position(uint32_t slot, uint64_t *played_bytes,
                                 uint32_t *queued_buffers);

/* The speakers a slot's sound is placed on, in the order of the Xbox's first
   six mix bins (DSMIXBIN_FRONT_LEFT .. DSMIXBIN_BACK_RIGHT) -- which is also
   SDL's and WAVEFORMATEXTENSIBLE's 5.1 order. */
enum {
    RECOMP_SPEAKER_FRONT_LEFT, RECOMP_SPEAKER_FRONT_RIGHT, RECOMP_SPEAKER_CENTER,
    RECOMP_SPEAKER_LFE, RECOMP_SPEAKER_BACK_LEFT, RECOMP_SPEAKER_BACK_RIGHT,
    RECOMP_SPEAKERS
};

/* A voice's filter, as XAudio2 and the console's voice processor both run
   it: a state-variable low-pass with coefficient frequency = 2 sin(pi fc/fs)
   (0..1, at the 48 kHz mixing rate) and damping one_over_q. */
typedef struct RecompAudioFilter {
    int   low_pass;                 /* 0: no filter */
    float frequency, one_over_q;
} RecompAudioFilter;

/* Where a slot's sound goes and how fast it plays.

   levels[c][s] is the linear gain from source channel c (0, or 0 and 1 for
   stereo) to speaker s, on top of the submission's own volume. The backend
   folds speakers the device does not have into the ones it does (centre to
   both fronts, backs to sides or fronts, at -3 dB; LFE where there is one).

   reverb[c] is the gain from source channel c into the reverb
   (recomp_audio_output_set_reverb), on top of the volume too.

   ratio plays the slot that much faster or slower than the rate it is
   submitted at (1 = as submitted), without restarting its voice: the
   submitted bytes keep their meaning, and recomp_audio_output_position still
   counts them. Clamped to 1/8..8. */
/* The head model (hle_dsound_3d.c: 3D SOUND in the VR menu): a mono voice
   on a two-speaker device heard as by two ears on a head, the levels above
   being each ear's gain. Each ear hears the sound `delay` seconds after it
   reached the head, through the head's shadow: Brown and Duda's one-pole,
   one-zero filter, flat at low frequencies and `shadow` times as loud at
   high ones (2 for the ear facing the sound, 0.1 deep in the shadow), with
   its corner where the head's size puts it. `rear` (0 ahead, 1 straight
   behind) dulls the highs of a sound behind, as the outer ear does.
   on = 0, or any other voice or device, plays without it.

   measured = 1 hears it through measured ears instead (audio_hrtf.h): each
   ear's filter is the measured one for `dir`, where the sound is from the
   head (a unit vector: x right, y up, z ahead), taken `round` of the way
   from no filter at all (0, a sound at the head's centre) to the whole of
   it (1); `delay` is still each ear's, and shadow and rear are not used.
   Ignored, and the round head used, where there are no measured ears.

   The ears are worked out as the device takes the sound, not when it is
   submitted (audio_output_sdl.c, "pull"): a voice with them on hears each
   new mix within the device's own buffer, however much it has queued.

   distant (0..1) is how far off the sound is, for its distance low-pass: 0 at
   or inside its minimum distance (no filter), 1 at its maximum (the highs
   down to RECOMP_EAR_FAR_HZ), by the log of the distance between.

   occluded (0..1) is how much solid stands between the sound and the
   listener (xbox_ds3d_set_occlusion_fn, include/xbox_ds3d.h), already
   smoothed: it pulls the same low-pass's corner toward
   RECOMP_EAR_OCCLUDED_HZ, so one filter carries both. 0 leaves the filter
   exactly as distance alone sets it.

   place = 1 says `at` is the sound in the listener's frame (x right, y up,
   z ahead, metres), as the title placed it, before any head roll. The
   mixer then places measured ears again from `at` by the head's newest
   pose against the title's camera (recomp_audio_output_set_head), as the
   device takes the sound; with no pose to hand it hears them as given. */
typedef struct RecompAudioEars {
    int   on;
    float delay[2];                 /* seconds: left ear, right ear */
    float shadow[2];
    float rear;
    int   measured;
    float dir[3];
    float round;
    float distant;              /* not named far: windows.h defines far as nothing */
    int   place;
    float at[3];
    float occluded;
} RecompAudioEars;
/* The distance low-pass's corners: open (no filter), at a sound's maximum
   distance, and behind walls (occluded 1, whatever the distance): a wall
   passes the lows and takes most of what is above about 1 kHz. */
#define RECOMP_EAR_OPEN_HZ     20000.0f
#define RECOMP_EAR_FAR_HZ      4000.0f
#define RECOMP_EAR_OCCLUDED_HZ 1600.0f

/* The head now against the camera the title placed its sounds from: its
   axes and its position in that camera's frame (x right, y up, z ahead;
   metres). The leaning and the turning since the title's frame, which the
   title's own placement does not have. */
typedef struct RecompAudioHead {
    float right[3], up[3], ahead[3];
    float pos[3];
} RecompAudioHead;
/* Fills *out and returns 1 when a pose applies to the 3D voices now, else
   0. Called from the device's own thread, often: it must never block. */
typedef int (*RecompAudioHeadFn)(RecompAudioHead *out);
/* Where the mixer asks for the head (NULL: nowhere, every voice heard as
   placed). A backend without the head model ignores it. */
void recomp_audio_output_set_head(RecompAudioHeadFn fn);
/* Whether measured ears are there to be heard (audio_hrtf.h): 0 on a
   backend or build without them. */
int recomp_audio_output_hrtf_ready(void);
#define RECOMP_EAR_HEAD_RADIUS 0.0875f      /* metres, Brown and Duda's */
#define RECOMP_EAR_SOUND_SPEED 343.0f       /* metres a second */

typedef struct RecompAudioMix {
    float levels[2][RECOMP_SPEAKERS];
    float reverb[2];
    float ratio;
    RecompAudioFilter filter;
    RecompAudioEars ears;
} RecompAudioMix;

/* From the next submission on, and for every voice the slot gets until it is
   changed or cleared. A slot that never had a mix set plays exactly as
   before: each channel to the device's default mapping, at the submitted
   rate, dry. Clearing a slot's mix gives its next voice that again; the
   voice it has now keeps what it has rather than being restarted, which
   would drop what it has queued. */
void recomp_audio_output_set_mix(uint32_t slot, const RecompAudioMix *mix);
void recomp_audio_output_clear_mix(uint32_t slot);

/* The room every voice's reverb send feeds: DSI3DL2LISTENER, which is also
   XAudio2's I3DL2 reverb description without its wet/dry mix. NULL, or a
   room of -10000 and below, is no reverb. */
typedef struct RecompI3dl2 {
    int32_t room, room_hf;
    float   room_rolloff_factor, decay_time, decay_hf_ratio;
    int32_t reflections;
    float   reflections_delay;
    int32_t reverb;
    float   reverb_delay, diffusion, density, hf_reference;
} RecompI3dl2;
void recomp_audio_output_set_reverb(const RecompI3dl2 *room);

/* Mix-in buffers (DSBCAPS_MIXIN): voices routed into one are summed into a
   submix of `channels` channels, which then plays as a voice of its own with
   `mix` and `volume_hundredth_db`. `key` names the submix (the title's
   interface pointer for the mix-in buffer). recomp_audio_output_route sends
   a slot to a submix, or back to the speakers with key 0; a routed slot's own
   levels and reverb send are replaced by the submix's input. */
void recomp_audio_output_set_submix(uint32_t key, uint32_t channels,
                                    const RecompAudioMix *mix,
                                    int32_t volume_hundredth_db);
void recomp_audio_output_route(uint32_t slot, uint32_t key);

/* The APU path's output (docs/technical/audio-architecture.md): the speaker
   stage's mix as one stream, instead of a host voice per title voice.
   `frames` is `count` interleaved frames of RECOMP_MIX_CHANNELS floats at
   `rate`: the six Xbox speakers in RecompSpeaker order, then the I3DL2
   reverb send (mix bin 10), which feeds the room set with
   recomp_audio_output_set_reverb. Folded onto the device by audio_speakers.h.
   Returns 0 when refused: no device yet, or the stream could not be made. */
#define RECOMP_MIX_CHANNELS (RECOMP_SPEAKERS + 1)
int recomp_audio_output_mix_submit(const float *frames, uint32_t count, uint32_t rate);

/* Milliseconds of that stream submitted and not yet played, so the producer
   can run at the device's pace; -1 when there is no device to ask, and the
   producer keeps its own clock. */
int recomp_audio_output_mix_queued_ms(void);

#ifdef __cplusplus
}
#endif

#endif
