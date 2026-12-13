/*
 * audio_output_sdl.c -- SDL3 output for replaced DirectSound buffers, the
 * host side of audio_output.h on every platform but Windows.
 *
 * The same contract and the same switches as audio_output_xaudio2.cpp, which
 * is the reference; where it says something below, this does the same:
 *
 *   - RECOMP_AUDIO_GAIN (0..1, absent = 1): the host master gain. 0 opens no
 *     device at all, so nothing reports a play position and the streams fall
 *     back to their own clocks. An invalid value also opens none.
 *   - RECOMP_MUTE=1: the device opens and plays at gain 0, so the play
 *     position is the device's own, exactly as an audible run's would be.
 *   - Each slot (buffers, streams, then the movie: audio_output.h) is its own
 *     voice, here an SDL_AudioStream bound to one device; SDL mixes them.
 *   - At most kQueueSize submissions in flight per voice. A full queue
 *     refuses (returns 0) and the stream offers the chunk again, never steps
 *     over it (CLAUDE.md, "Audio de-sync was dropped sound").
 *   - recomp_audio_output_position is the device's clock: bytes the device
 *     has pulled from the voice since it was created, and the submissions
 *     not yet wholly pulled.
 *
 * SDL's stream does its own conversion and resampling to the device format,
 * so a voice is just a source format, a gain, and a FIFO of the submission
 * sizes (the stream holds the bytes).
 */
#include "audio_output.h"
#include "audio_speakers.h"
#include "audio_health.h"
#include "audio_reverb.h"
#include "audio_hrtf.h"
#include "audio_ears.h"

#include <SDL3/SDL.h>

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VOICE_COUNT     RECOMP_AUDIO_VOICE_COUNT   /* buffers, streams, movie: audio_output.h */
#define QUEUE_SIZE      64u          /* audio_output_xaudio2.cpp kQueueSize */
#define MAX_BUFFER      160000u
#define MIN_RATE        1000u
#define MAX_RATE        200000u
#define RESAMPLER_SLACK_FRAMES 8u

struct pull_state;

typedef struct {
    SDL_AudioStream *stream;
    /* A voice made with the head model on: its sound waits here, heard by
     * the ears as the device takes it (pull_state, below). NULL otherwise. */
    struct pull_state *pull;
    /* A pull voice's own volume (the submission's), when it is heard in
     * the ears' levels rather than as SDL's stream gain (ramp_3d). */
    float    vol;
    /* The voice's reverb send, for the native path's room (the bus below):
     * the same submissions at the same rate and ratio as the voice, so SDL
     * resamples the two alike and the send reaches the room in step with
     * the dry sound. NULL until the voice has a send and there is a room. */
    SDL_AudioStream *send;
    uint32_t sample_rate, channels, bits_per_sample;
    uint64_t submitted;              /* bytes put into the stream, in the caller's format */
    uint64_t chunk_end[QUEUE_SIZE];  /* FIFO: cumulative end of each submission */
    uint32_t front, queued;
    /* The stream takes 5.1 float frames made from the caller's PCM with the
     * slot's mix applied (recomp_audio_output_set_mix), so the bytes SDL
     * holds are MIX_FRAME_BYTES per caller frame. */
    int      mixed;
    uint32_t mix_applied;
    /* RECOMP_AUDIO_METER: submissions that found the voice already empty
     * (it ran dry: a gap in that voice), and the last two samples sent, to
     * see whether the next submission joins on smoothly. */
    uint32_t dry, joins, bad_joins, gain_steps, big_gain_steps, remade, level_steps;
    float    last_levels[2][RECOMP_SPEAKERS];
    float    last_gain;
    int16_t  tail[2];
    int      have_tail;
} voice;

/* The head model's state for one voice (RecompAudioEars; ears_run below):
 * the sound as it reached the head, which each ear reads a moment later (a
 * power of two, with room for the far ear's 0.66 ms at the highest rates a
 * voice is submitted at: 64 frames at 96 kHz); each ear's delay and gain
 * where the last block ended, so a change glides over the next block instead
 * of jumping; for the round head, each ear's shadow filter's last input and
 * output, and the low part of a sound behind; for measured ears, what each
 * ear heard last (RECOMP_HRTF_TAPS of it, twice over, so a filter reads it
 * in one run), the filters it was heard through and what they were made
 * for. */
#define EAR_RING 128u
#define HT       RECOMP_HRTF_TAPS

typedef struct {
    int      live;
    uint32_t pos;
    float    ring[EAR_RING];
    float    delay[2], gain[2];
    float    x1[2], y1[2], rear_low;
    int      have_h;
    uint32_t hpos;
    float    hist[2][2 * HT];
    float    h[2][HT];
    float    dir[3], round;
    float    lp_y, lp_a;             /* the distance low-pass: its output, its coefficient */
} ear_state;

/* A voice with the head model on is heard through it as the device takes
 * its sound, not as it is submitted ("pull"). Submitted sound waits here as
 * one channel, after the voice's own filter; SDL asks for more each time
 * the device runs (pull_more, on SDL's audio thread, with the stream locked)
 * and is given it through the newest ears and levels, which the slot's mix
 * publishes here the moment it changes. A sound submitted 50 ms ahead
 * (hle_dsound.c's pre-roll) or more is so placed where it is when it is
 * heard, not where it was when it was queued: a turn of the head reaches
 * the ears within the device's own buffer.
 *
 * Locking: SDL holds the device's and the stream's locks round pull_more,
 * which takes only `lock`. Nothing holding `lock` calls SDL or takes
 * g_lock, and g_lock is taken before `lock`, never after. */
#define PULL_BLOCK 512u

typedef struct pull_state {
    pthread_mutex_t lock;
    float   *fifo;                   /* ring of mono frames not yet given to SDL */
    uint32_t cap, head, count;
    int      released, flushed;      /* let go of (release_voice); its end told to SDL */
    RecompAudioEars ears;            /* the newest, from the slot's mix */
    float    gain[2];                /* each ear's level, the slot's levels folded */
    uint32_t rate;
    const RecompHrtf *hrtf;          /* the measured set at the voice's rate, or NULL */
    ear_state st;
    float    in[PULL_BLOCK], out[2 * PULL_BLOCK];
} pull_state;

/* recomp_audio_output_set_mix / _route, per slot (see the XAudio2 file),
 * and the slot's filter state. */
typedef struct {
    int      set;
    RecompAudioMix mix;
    uint32_t generation;
    uint32_t route;                  /* mix-in submix key, 0 = speakers */
    float    svf_low[2], svf_band[2];
    /* The head model for a voice that was not made with it on, worked out
     * as the sound is submitted: its state, and the measured set at the
     * voice's rate. */
    ear_state ears;
    const RecompHrtf *hrtf;
    uint32_t hrtf_rate;
    /* A 3D voice's reverb send where the last submission ended, so a new
     * level glides across the next instead of stepping (ramp_3d). */
    float    send_at[2];
    int      send_live;
} slot_mix;

/* A mix-in buffer's submix. Mixing is linear, so a voice routed into one is
 * the voice's channels taken through the submix's levels and gain: composed
 * per voice here, with no second mixing stage. */
typedef struct {
    uint32_t key, channels;
    RecompAudioMix mix;
    float gain;
} submix;
#define SUBMIXES 32u

/* Every voice is handed to SDL as float frames in the device's own channel
 * layout, with its mix and the fold-down (audio_speakers.h) already applied:
 * SDL's 5.1-to-stereo conversion would play a mixed voice 10 dB under an
 * unmixed one, and a voice whose format changed with its mix had to be
 * remade, losing what it had queued. Set when the device opens, before any
 * voice exists. */
static uint32_t g_out_channels = 2u;
static float    g_fold[RECOMP_SPEAKERS][RECOMP_FOLD_MAX_CHANNELS];
#define MIX_FRAME_BYTES (g_out_channels * 4u)
#define MAX_RATIO       8.0f

static pthread_mutex_t   g_lock = PTHREAD_MUTEX_INITIALIZER;
static SDL_AudioDeviceID g_device;
static voice             g_voices[VOICE_COUNT];
/* Voices let go of by release_voice, playing out what they hold. */
#define DRAINING_MAX 64u
static SDL_AudioStream  *g_draining[DRAINING_MAX];
static struct pull_state *g_draining_pull[DRAINING_MAX];   /* a pull voice's, beside its stream */
static slot_mix          g_mixes[VOICE_COUNT];
static submix            g_submixes[SUBMIXES];
static int               g_reported_nonzero[VOICE_COUNT];
static int               g_attempted, g_summary_printed;
static unsigned long long g_submitted_buffers, g_submitted_bytes, g_nonzero_buffers;
static unsigned long long g_dropped_buffers;

static void drop_buffer(uint32_t slot, const char *reason)
{
    ++g_dropped_buffers;
    recomp_audio_health_refused();
    if (g_dropped_buffers <= 4 || (g_dropped_buffers & (g_dropped_buffers - 1)) == 0)
        fprintf(stderr, "[audio-output] dropped=%llu slot=%u reason=%s\n",
                g_dropped_buffers, slot, reason);
}

static void pull_free(struct pull_state *p);
static uint32_t pull_waiting(struct pull_state *p);

static void destroy_voice(voice *v)
{
    if (v->stream)
        SDL_DestroyAudioStream(v->stream);     /* unbinds it from the device: no callback after */
    if (v->send)
        SDL_DestroyAudioStream(v->send);
    pull_free(v->pull);
    memset(v, 0, sizeof *v);
}

/* Bytes the device has taken from the voice. The stream reports what is
 * still waiting in the source format, so the rest has been pulled. */
static uint64_t voice_played(voice *v)
{
    /* A pull voice's waiting frames first, then the stream's: the device may
     * move some from one to the other between the two, and counted twice
     * they make the voice a moment behind, never ahead. */
    uint64_t pulled = pull_waiting(v->pull);
    int queued_bytes = v->stream ? SDL_GetAudioStreamQueued(v->stream) : 0;
    uint32_t frame = v->channels * (v->bits_per_sample / 8);
    uint64_t waiting;

    if (queued_bytes < 0)
        queued_bytes = 0;
    /* In the caller's bytes: a mixed stream holds 5.1 float frames. */
    waiting = v->mixed ? ((uint64_t)queued_bytes / MIX_FRAME_BYTES + pulled) * frame
                       : (uint64_t)queued_bytes;
    /* SDL's resampler keeps its last few input frames (at most 7,
     * RESAMPLER_MAX_PADDING_FRAMES) until more arrive, so a voice that has
     * run dry never reaches zero and its last submission would never
     * complete. XAudio2 plays those out; count them as played. */
    if (waiting <= RESAMPLER_SLACK_FRAMES * frame)
        waiting = 0;
    return waiting >= v->submitted ? 0 : v->submitted - waiting;
}

static const submix *find_submix(uint32_t key)
{
    uint32_t i;
    for (i = 0; key && i < SUBMIXES; i++)
        if (g_submixes[i].key == key)
            return &g_submixes[i];
    return NULL;
}

/* Whether the slot plays through a mix, and which: its own, or its own pitch
 * and filter with the levels of the submix it is routed to. */
static int effective_mix(uint32_t slot, uint32_t channels, RecompAudioMix *out)
{
    const slot_mix *m = &g_mixes[slot];
    const submix *sub = find_submix(m->route);
    uint32_t c, o, s;

    if (!m->set && !sub)
        return 0;
    if (m->set) {
        *out = m->mix;
    } else {
        memset(out, 0, sizeof *out);
        out->ratio = 1.0f;
    }
    if (sub) {
        memset(out->levels, 0, sizeof out->levels);
        memset(out->reverb, 0, sizeof out->reverb);
        out->ears.on = 0;           /* the submix's levels are not ears */
        for (c = 0; c < channels && c < 2u; c++)
            for (o = 0; o < sub->channels && o < 2u; o++) {
                float into;
                if (!(channels == 1u || sub->channels == 1u || o == c))
                    continue;
                into = (sub->channels == 1u && channels == 2u) ? 0.5f : 1.0f;
                for (s = 0; s < RECOMP_SPEAKERS; s++)
                    out->levels[c][s] += into * sub->mix.levels[o][s] * sub->gain;
            }
    }
    return 1;
}

/* ── The native path's room ──────────────────────────────────────
 *
 * SDL mixes each voice as a stream of its own, so there is no one place
 * where the voices' reverb sends add up -- and a send summed when it is
 * submitted would reach the room before the dry sound, by however much the
 * voice has queued. So the sends are streams too (voice.send), bound to a
 * second logical device on the same output: SDL mixes them in device time,
 * as it mixes the voices, and that device's post-mix runs the room over the
 * summed send and replaces it with the wet sound. Nothing of the dry send is
 * ever heard. The bus is mixed after the main device's post-mix, so the
 * limiter does not see the wet sound. SDL applies a logical device's gain to
 * its streams before its post-mix, so the bus keeps the device's gain and a
 * muted run (RECOMP_MUTE) silences the wet sound in the post-mix instead,
 * after the room has run -- as the main device's post-mix does.
 *
 * The send streams carry the send in channel 0 of the device's layout, so
 * SDL does no channel conversion on the way to the bus. */
static SDL_AudioDeviceID g_bus;
static int               g_post_muted;          /* defined with the post-mix below */
static RecompReverb     *g_bus_reverb;
static pthread_mutex_t   g_bus_lock = PTHREAD_MUTEX_INITIALIZER;   /* g_bus_reverb only */
static int               g_bus_room;                              /* a room to hear */
/* What reached the bus and what left it (tests/audio_output): frames with a
 * send in them, frames with wet sound, and when each was first seen. */
static uint64_t g_bus_send_frames, g_bus_wet_frames, g_bus_first_send_ns, g_bus_first_wet_ns;

void recomp_audio_output_reverb_stats(uint64_t *send_frames, uint64_t *wet_frames,
                                      uint64_t *first_send_ns, uint64_t *first_wet_ns)
{
    pthread_mutex_lock(&g_bus_lock);
    if (send_frames) *send_frames = g_bus_send_frames;
    if (wet_frames) *wet_frames = g_bus_wet_frames;
    if (first_send_ns) *first_send_ns = g_bus_first_send_ns;
    if (first_wet_ns) *first_wet_ns = g_bus_first_wet_ns;
    pthread_mutex_unlock(&g_bus_lock);
}

static void SDLCALL bus_postmix(void *userdata, const SDL_AudioSpec *spec, float *buffer, int buflen)
{
    static float in[512], wet[2 * 512];
    uint32_t n = spec->channels > 0 ? (uint32_t)spec->channels : 2u;
    uint32_t frames = (uint32_t)buflen / (n * (uint32_t)sizeof(float)), done = 0, f;

    (void)userdata;
    pthread_mutex_lock(&g_bus_lock);
    while (done < frames) {
        uint32_t chunk = frames - done < 512u ? frames - done : 512u;
        float *b = buffer + (size_t)done * n;
        for (f = 0; f < chunk; f++)
            in[f] = b[(size_t)f * n];
        memset(wet, 0, sizeof(float) * 2u * chunk);
        if (recomp_reverb_active(g_bus_reverb))
            recomp_reverb_process(g_bus_reverb, in, 1, wet, wet + 1, 2, chunk);
        for (f = 0; f < chunk; f++) {
            if (fabsf(in[f]) > 1e-6f) {
                g_bus_send_frames++;
                if (!g_bus_first_send_ns) g_bus_first_send_ns = SDL_GetTicksNS();
            }
            if (fabsf(wet[2 * f]) + fabsf(wet[2 * f + 1]) > 1e-6f) {
                g_bus_wet_frames++;
                if (!g_bus_first_wet_ns) g_bus_first_wet_ns = SDL_GetTicksNS();
            }
        }
        if (g_post_muted)
            memset(wet, 0, sizeof(float) * 2u * chunk);
        memset(b, 0, sizeof(float) * n * chunk);
        for (f = 0; f < chunk; f++) {
            if (n >= 2) {
                b[(size_t)f * n] = wet[2 * f];
                b[(size_t)f * n + 1] = wet[2 * f + 1];
            } else {
                b[f] = 0.70710678f * (wet[2 * f] + wet[2 * f + 1]);
            }
        }
        done += chunk;
    }
    pthread_mutex_unlock(&g_bus_lock);
}

/* Opens the bus beside the main device; 0 leaves the native path dry. */
static SDL_AudioDeviceID bus_open(float gain)
{
    SDL_AudioDeviceID bus = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, NULL);
    if (!bus)
        return 0;
    if (!SDL_SetAudioPostmixCallback(bus, bus_postmix, NULL)) {
        SDL_CloseAudioDevice(bus);
        return 0;        /* the dry sends would be heard: no bus at all */
    }
    SDL_SetAudioDeviceGain(bus, gain);
    return bus;
}

/* ── 3D voices: glides, and the head now ──────────────────────────
 *
 * A 3D voice heard through the ears (in VR) changes level every frame of
 * the title's as it and the listener move. The ears' levels already glide
 * across each block (ears_run); two other levels did not:
 *
 *   - its volume, which SDL applies as the stream's gain, one value for
 *     each block the device takes: a change stepped at the block's start.
 *     A pull voice's volume is now part of the ears' levels instead
 *     (pull_publish), so it glides with them, at the same moment.
 *   - its reverb send, worked out with its sound as it is submitted: one
 *     level for each submission. It now glides from where the last one
 *     ended (mix_pcm).
 *
 * RECOMP_AUDIO_3D_RAMP=0 steps both again. 2D voices (music, menus) are
 * mixed as they always were, whichever it is. */
static int ramp_3d(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_AUDIO_3D_RAMP");
        on = !(e && strcmp(e, "0") == 0);
        fprintf(stderr, "[audio-output] 3D voices' volume and room send glide across each block: "
                "%s (RECOMP_AUDIO_3D_RAMP=0 steps them)\n", on ? "on" : "off");
    }
    return on;
}

/* The head's newest pose against the title's camera (audio_output.h,
 * recomp_audio_output_set_head), and the ears placed again by it: the
 * sound's place in the listener's frame (RecompAudioEars.at) less the
 * head's lean, turned into the head's own axes -- which carry its roll,
 * so none is added. A sound the title puts at its camera (within half a
 * metre: the player's own) stays at the middle of the head, as placed:
 * the lean is taken off it in full only from a metre out. */
#define EAR_LEAN_IN  0.5f
#define EAR_LEAN_OUT 1.0f

static RecompAudioHeadFn g_head_fn;

void recomp_audio_output_set_head(RecompAudioHeadFn fn)
{
    __atomic_store_n(&g_head_fn, fn, __ATOMIC_RELEASE);
}

static int ears_by_head(const RecompAudioEars *in, RecompAudioEars *out)
{
    RecompAudioHeadFn fn = __atomic_load_n(&g_head_fn, __ATOMIC_ACQUIRE);
    RecompAudioHead h;
    float d[3], at, w, x, y, z, m;
    uint32_t k;

    if (!fn || !in->on || !in->measured || !in->place || !fn(&h))
        return 0;
    at = sqrtf(in->at[0] * in->at[0] + in->at[1] * in->at[1] + in->at[2] * in->at[2]);
    w = (at - EAR_LEAN_IN) / (EAR_LEAN_OUT - EAR_LEAN_IN);
    if (!(w > 0.0f)) w = 0.0f;
    if (w > 1.0f) w = 1.0f;
    for (k = 0; k < 3u; k++)
        d[k] = in->at[k] - w * h.pos[k];
    x = d[0] * h.right[0] + d[1] * h.right[1] + d[2] * h.right[2];
    y = d[0] * h.up[0] + d[1] * h.up[1] + d[2] * h.up[2];
    z = d[0] * h.ahead[0] + d[1] * h.ahead[1] + d[2] * h.ahead[2];
    m = sqrtf(x * x + y * y + z * z);
    *out = *in;
    if (m > 0.0f)
        recomp_ears_measured(out, x / m, y / m, z / m, m, 0.0f);
    else
        recomp_ears_measured(out, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f);
    return 1;
}

/* ── The head model (RecompAudioEars) ────────────────────────────
 *
 * One channel in, two ears out, a block at a time, for a mono voice on a
 * two-speaker device: the sound as it reached the head, which each ear reads
 * its delay later (between two frames), then each ear's filter, then its
 * level. Delays and levels glide from where the last block left them to the
 * new ones across the block, so a sound moving about the head bends a
 * little in pitch, as it would, rather than clicking.
 *
 * The round head: each ear's shadow is Brown and Duda's filter, H(s) = (1 +
 * shadow s / 2w0) / (1 + s / 2w0) with w0 = c / a (the speed of sound over
 * the head's radius: a corner near 1.2 kHz), taken to the voice's rate by
 * the bilinear transform; a sound behind keeps its low part (a one-pole
 * low-pass at EAR_REAR_HZ) and has the highs dulled, to EAR_REAR_KEEP of
 * them straight behind (-6 dB).
 *
 * Measured ears (audio_hrtf.h): each ear's measured filter for the sound's
 * direction, blended toward no filter as the sound nears the head's middle.
 * When the direction moves, the block is heard through both the old filters
 * and the new, faded from one to the other across it.
 *
 * Before either, the distance low-pass (RecompAudioEars.distant): one pole,
 * y += a (x - y), heard by both ears alike. Its corner falls from
 * RECOMP_EAR_OPEN_HZ to RECOMP_EAR_FAR_HZ by equal steps of pitch as `distant`
 * goes from 0 to 1, and a is lifted toward 1 by however near `distant` is to 0,
 * so at 0 it is exactly 1 -- no filter -- with nothing to jump over on the
 * way. a glides across each block from where the last one left it, as the
 * delays and levels do.
 *
 * Occlusion (RecompAudioEars.occluded, 0..1) is the same filter, not a
 * second one after it: the corner distance gives is moved toward
 * RECOMP_EAR_OCCLUDED_HZ by that share of the way in pitch (a corner
 * already below it stays). The lift toward no filter is then taken from
 * where the corner ended up, so a near sound behind a wall is filtered too.
 * With occluded 0 the arithmetic is the distance's alone, unchanged. */
#define EAR_REAR_HZ   3000.0f
#define EAR_REAR_KEEP 0.5f

static float far_coefficient(float distant, float occluded, uint32_t rate)
{
    float t = distant, fc, af, ao, a;

    if (occluded > 0.0f && rate) {
        float o = occluded > 1.0f ? 1.0f : occluded;
        if (!(t > 0.0f)) t = 0.0f;
        if (t > 1.0f) t = 1.0f;
        fc = RECOMP_EAR_OPEN_HZ * powf(RECOMP_EAR_FAR_HZ / RECOMP_EAR_OPEN_HZ, t);
        if (fc > RECOMP_EAR_OCCLUDED_HZ)
            fc *= powf(RECOMP_EAR_OCCLUDED_HZ / fc, o);
        /* How far down the distance scale that corner is, for the lift. */
        t = logf(fc / RECOMP_EAR_OPEN_HZ) / logf(RECOMP_EAR_FAR_HZ / RECOMP_EAR_OPEN_HZ);
        if (t > 1.0f) t = 1.0f;
        af = 1.0f - expf(-6.2831853f * fc / (float)rate);
        ao = 1.0f - expf(-6.2831853f * RECOMP_EAR_OPEN_HZ / (float)rate);
        a = af + (1.0f - ao) * (1.0f - t);
        return a > 1.0f ? 1.0f : a;
    }
    if (!(t > 0.0f) || !rate)
        return 1.0f;
    if (t > 1.0f)
        t = 1.0f;
    fc = RECOMP_EAR_OPEN_HZ * powf(RECOMP_EAR_FAR_HZ / RECOMP_EAR_OPEN_HZ, t);
    af = 1.0f - expf(-6.2831853f * fc / (float)rate);
    ao = 1.0f - expf(-6.2831853f * RECOMP_EAR_OPEN_HZ / (float)rate);
    a = af + (1.0f - ao) * (1.0f - t);
    return a > 1.0f ? 1.0f : a;
}

#if defined(__aarch64__)
#include <arm_neon.h>
static inline float dot_taps(const float *h, const float *x)
{
    float32x4_t a0 = vdupq_n_f32(0.0f), a1 = a0, a2 = a0, a3 = a0;
    uint32_t k;
    for (k = 0; k < HT; k += 16u) {
        a0 = vfmaq_f32(a0, vld1q_f32(h + k), vld1q_f32(x + k));
        a1 = vfmaq_f32(a1, vld1q_f32(h + k + 4u), vld1q_f32(x + k + 4u));
        a2 = vfmaq_f32(a2, vld1q_f32(h + k + 8u), vld1q_f32(x + k + 8u));
        a3 = vfmaq_f32(a3, vld1q_f32(h + k + 12u), vld1q_f32(x + k + 12u));
    }
    return vaddvq_f32(vaddq_f32(vaddq_f32(a0, a1), vaddq_f32(a2, a3)));
}
#else
static inline float dot_taps(const float *h, const float *x)
{
    float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
    uint32_t k;
    for (k = 0; k < HT; k += 4u) {
        s0 += h[k] * x[k];
        s1 += h[k + 1u] * x[k + 1u];
        s2 += h[k + 2u] * x[k + 2u];
        s3 += h[k + 3u] * x[k + 3u];
    }
    return (s0 + s1) + (s2 + s3);
}
#endif

/* Whether the measured filters need making again: the direction moved by
 * more than about half a degree, or the blend by more than a little. */
static int ears_moved(const ear_state *st, const RecompAudioEars *ears, float round)
{
    float d = st->dir[0] * ears->dir[0] + st->dir[1] * ears->dir[1] + st->dir[2] * ears->dir[2];
    return d < 0.99995f || fabsf(st->round - round) > 0.002f;
}

/* `in` mono, `out` two channels interleaved (written, not added to). */
static void ears_run(ear_state *st, const RecompAudioEars *ears, const float gain_to[2],
                     const RecompHrtf *hrtf, uint32_t rate, const float *in, float *out,
                     uint32_t frames)
{
    float dfrom[2], dstep[2], gfrom[2], gstep[2];
    float b0[2], b1[2], a1[2], rear_k = 0.0f, rear_keep = 1.0f;
    float hn[2][HT];
    float lp_to = far_coefficient(ears->distant, ears->occluded, rate), lp_from, lp_step;
    int measured = ears->measured && hrtf, fresh = !st->live, fade = 0, lp;
    uint32_t f, e, k;

    if (!frames || !rate)
        return;
    if (fresh) {
        memset(st, 0, sizeof *st);
        st->live = 1;
        st->lp_a = lp_to;
    }
    lp_from = st->lp_a;
    lp_step = (lp_to - lp_from) / (float)frames;
    st->lp_a = lp_to;
    lp = lp_from < 1.0f || lp_to < 1.0f;
    /* Only the difference between the ears is heard: the delay both share
     * (a quarter of a millisecond for a sound ahead) is taken off, so the
     * nearer ear reads whole frames and only the far one is read between
     * two (which dulls it a little, as its shadow does anyway). */
    float common = ears->delay[0] < ears->delay[1] ? ears->delay[0] : ears->delay[1];
    if (!(common > 0.0f)) common = 0.0f;
    for (e = 0; e < 2u; e++) {
        float to = (ears->delay[e] - common) * (float)rate;
        if (!(to >= 0.0f)) to = 0.0f;
        if (to > (float)(EAR_RING - 2u)) to = (float)(EAR_RING - 2u);
        if (fresh) {
            st->delay[e] = to;
            st->gain[e] = gain_to[e];
        }
        dfrom[e] = st->delay[e];
        dstep[e] = (to - dfrom[e]) / (float)frames;
        st->delay[e] = to;
        gfrom[e] = st->gain[e];
        gstep[e] = (gain_to[e] - gfrom[e]) / (float)frames;
        st->gain[e] = gain_to[e];
    }
    if (measured) {
        float round = ears->round;
        if (!(round >= 0.0f)) round = 0.0f;
        if (round > 1.0f) round = 1.0f;
        if (!st->have_h || ears_moved(st, ears, round)) {
            recomp_hrtf_filters(hrtf, ears->dir, hn[0], hn[1]);
            for (e = 0; e < 2u; e++) {
                for (k = 0; k < HT; k++)
                    hn[e][k] *= round;
                hn[e][0] += 1.0f - round;
            }
            if (st->have_h)
                fade = 1;
            else
                memcpy(st->h, hn, sizeof st->h);
            st->have_h = 1;
            memcpy(st->dir, ears->dir, sizeof st->dir);
            st->round = round;
        }
    } else {
        const float w2 = 2.0f * RECOMP_EAR_SOUND_SPEED / RECOMP_EAR_HEAD_RADIUS;
        const float k2 = 2.0f * (float)rate;
        float behind = ears->rear;
        st->have_h = 0;
        for (e = 0; e < 2u; e++) {
            float shadow = ears->shadow[e];
            if (!(shadow > 0.0f)) shadow = 1.0f;
            b0[e] = (w2 + shadow * k2) / (w2 + k2);
            b1[e] = (w2 - shadow * k2) / (w2 + k2);
            a1[e] = (w2 - k2) / (w2 + k2);
        }
        if (!(behind >= 0.0f)) behind = 0.0f;
        if (behind > 1.0f) behind = 1.0f;
        rear_k = 1.0f - expf(-6.2831853f * EAR_REAR_HZ / (float)rate);
        rear_keep = 1.0f - (1.0f - EAR_REAR_KEEP) * behind;
    }

    for (f = 0; f < frames; f++) {
        float x = in[f], fade_w = (float)(f + 1u) / (float)frames;
        if (lp) {
            st->lp_y += (lp_from + lp_step * (float)(f + 1u)) * (x - st->lp_y);
            x = st->lp_y;
        } else {
            st->lp_y = x;           /* open: kept level with the sound, to close smoothly */
        }
        if (!measured) {
            st->rear_low += rear_k * (x - st->rear_low);
            x = st->rear_low + rear_keep * (x - st->rear_low);
        } else {
            st->hpos = st->hpos ? st->hpos - 1u : HT - 1u;
        }
        st->ring[st->pos & (EAR_RING - 1u)] = x;
        for (e = 0; e < 2u; e++) {
            float d = dfrom[e] + dstep[e] * (float)(f + 1u);
            uint32_t back = (uint32_t)d, at = st->pos - back;
            float t = d - (float)back, y;
            float heard = st->ring[at & (EAR_RING - 1u)] * (1.0f - t) +
                          st->ring[(at - 1u) & (EAR_RING - 1u)] * t;
            if (measured) {
                float *hx = st->hist[e];
                hx[st->hpos] = hx[st->hpos + HT] = heard;
                y = dot_taps(st->h[e], hx + st->hpos);
                if (fade)
                    y += fade_w * (dot_taps(hn[e], hx + st->hpos) - y);
            } else {
                y = b0[e] * heard + b1[e] * st->x1[e] - a1[e] * st->y1[e];
                st->x1[e] = heard;
                st->y1[e] = y;
            }
            out[2u * f + e] = y * (gfrom[e] + gstep[e] * (float)(f + 1u));
        }
        st->pos++;
    }
    if (fade)
        memcpy(st->h, hn, sizeof st->h);
}

/* Each ear's level for a mono voice on two speakers: the slot's levels
 * folded onto the device (audio_speakers.h). */
static void ear_gains(const RecompAudioMix *mix, float gain[2])
{
    uint32_t e, s;
    for (e = 0; e < 2u; e++) {
        gain[e] = 0.0f;
        for (s = 0; s < RECOMP_SPEAKERS; s++)
            gain[e] += mix->levels[0][s] * g_fold[s][e];
    }
}

/* The caller's PCM as float frames in the device's layout with the slot's
 * mix applied: the voice's low-pass (a state-variable filter, as the
 * console's and XAudio2's are) on each channel, then its speaker levels,
 * folded onto the device's channels -- or, with the head model on, heard by
 * the ears (ears_run). `mono_only` (a pull voice): the one channel after the
 * filter, for the ears to hear later; *out_bytes is then 4 a frame. The
 * reverb send, filtered as the dry path is, in channel 0 of the device's
 * layout, either way. */
static float *mix_pcm(slot_mix *m, const RecompAudioMix *mix, const uint8_t *pcm,
                      uint32_t bytes, uint32_t channels, uint32_t bits, uint32_t rate,
                      uint32_t *out_bytes, float **send_out, int mono_only)
{
    static float *buf, *sendbuf, *monobuf;
    static uint32_t cap, sendcap, monocap;
    uint32_t frame = channels * (bits / 8), frames = bytes / frame, f, c, s;
    uint32_t need = frames * MIX_FRAME_BYTES;
    float into[2][RECOMP_FOLD_MAX_CHANNELS];
    uint32_t n = g_out_channels, k;
    float *sendp = NULL, *mono = NULL;
    float sfrom[2] = { 0.0f, 0.0f }, sstep[2] = { 0.0f, 0.0f };
    int ears = !mono_only && mix->ears.on && n == 2u && channels == 1u && rate > 0u;

    if (need > cap) {
        float *grown = (float *)realloc(buf, need);
        if (!grown)
            return NULL;
        buf = grown;
        cap = need;
    }
    if (mono_only || ears) {
        if (frames * 4u > monocap) {
            float *grown = (float *)realloc(monobuf, frames * 4u);
            if (!grown)
                return NULL;
            monobuf = grown;
            monocap = frames * 4u;
        }
        mono = monobuf;
    }
    if (send_out) {
        if (need > sendcap) {
            float *grown = (float *)realloc(sendbuf, need);
            if (!grown)
                return NULL;
            sendbuf = grown;
            sendcap = need;
        }
        memset(sendbuf, 0, need);
        sendp = sendbuf;
        *send_out = sendbuf;
    }
    /* The send's level: a 3D voice's (its ears on) from where the last
     * submission left it (ramp_3d); any other's as it is, unchanged. */
    for (c = 0; c < 2u; c++) {
        int glide = mix->ears.on && m->send_live && frames && ramp_3d();
        sfrom[c] = glide ? m->send_at[c] : mix->reverb[c];
        sstep[c] = glide ? (mix->reverb[c] - sfrom[c]) / (float)frames : 0.0f;
        m->send_at[c] = mix->reverb[c];
    }
    m->send_live = mix->ears.on && sendp;

    for (c = 0; c < 2u; c++)
        for (k = 0; k < n; k++) {
            into[c][k] = 0.0f;
            for (s = 0; s < RECOMP_SPEAKERS; s++)
                into[c][k] += mix->levels[c][s] * g_fold[s][k];
        }
    for (f = 0; f < frames; f++) {
        float *o = buf + (size_t)f * n;
        if (!mono)
            for (k = 0; k < n; k++)
                o[k] = 0.0f;
        for (c = 0; c < channels && c < 2u; c++) {
            float x = bits == 8u ? ((float)pcm[f * frame + c] - 128.0f) / 128.0f
                                 : (float)(int16_t)(pcm[f * frame + c * 2u] |
                                                    pcm[f * frame + c * 2u + 1u] << 8) / 32768.0f;
            if (mix->filter.low_pass) {
                float high = x - m->svf_low[c] - mix->filter.one_over_q * m->svf_band[c];
                m->svf_band[c] += mix->filter.frequency * high;
                m->svf_low[c] += mix->filter.frequency * m->svf_band[c];
                x = m->svf_low[c];
            }
            if (mono)
                mono[f] = x;              /* one channel: the ears' */
            else
                for (k = 0; k < n; k++)
                    o[k] += x * into[c][k];
            if (sendp)
                sendp[(size_t)f * n] += x * (sfrom[c] + sstep[c] * (float)(f + 1u));
        }
    }
    if (mono_only) {
        *out_bytes = frames * 4u;
        return mono;
    }
    if (ears) {
        float gain[2] = { into[0][0], into[0][1] };
        RecompAudioEars now;
        if (m->hrtf_rate != rate) {
            m->hrtf = recomp_hrtf_at(rate);
            m->hrtf_rate = rate;
        }
        ears_run(&m->ears, ears_by_head(&mix->ears, &now) ? &now : &mix->ears, gain, m->hrtf,
                 rate, mono, buf, frames);
    } else {
        m->ears.live = 0;
    }
    *out_bytes = need;
    return buf;
}

/* ── Pull voices (pull_state above) ───────────────────────────── */

static pull_state *pull_new(uint32_t rate)
{
    pull_state *p = (pull_state *)calloc(1, sizeof *p);
    if (!p)
        return NULL;
    pthread_mutex_init(&p->lock, NULL);
    p->rate = rate;
    p->hrtf = recomp_hrtf_at(rate);      /* here, never on SDL's thread */
    return p;
}

static void pull_free(pull_state *p)
{
    if (!p)
        return;
    pthread_mutex_destroy(&p->lock);
    free(p->fifo);
    free(p);
}

static uint32_t pull_waiting(pull_state *p)
{
    uint32_t n;
    if (!p)
        return 0;
    pthread_mutex_lock(&p->lock);
    n = p->count;
    pthread_mutex_unlock(&p->lock);
    return n;
}

/* The slot's newest mix, for the next block the device takes; `vol` is the
 * voice's own volume where the ears' levels carry it (ramp_3d), else 1. */
static void pull_publish(pull_state *p, const RecompAudioMix *mix, float vol)
{
    float gain[2];
    ear_gains(mix, gain);
    pthread_mutex_lock(&p->lock);
    p->ears = mix->ears;
    p->gain[0] = gain[0] * vol;
    p->gain[1] = gain[1] * vol;
    pthread_mutex_unlock(&p->lock);
}

static int pull_append(pull_state *p, const float *mono, uint32_t frames)
{
    uint32_t i, tail;
    pthread_mutex_lock(&p->lock);
    if (p->count + frames > p->cap) {
        uint32_t cap = p->cap ? p->cap : 4096u;
        float *grown;
        while (cap < p->count + frames)
            cap *= 2u;
        grown = (float *)malloc(sizeof(float) * cap);
        if (!grown) {
            pthread_mutex_unlock(&p->lock);
            return 0;
        }
        for (i = 0; i < p->count; i++)
            grown[i] = p->fifo[(p->head + i) % p->cap];
        free(p->fifo);
        p->fifo = grown;
        p->cap = cap;
        p->head = 0;
    }
    tail = (p->head + p->count) % p->cap;
    for (i = 0; i < frames; i++)
        p->fifo[(tail + i) % p->cap] = mono[i];
    p->count += frames;
    p->flushed = 0;
    pthread_mutex_unlock(&p->lock);
    return 1;
}

/* SDL's get callback: as much as the device asks for, heard by the ears as
 * they are now. On SDL's audio thread, the stream locked. */
static void SDLCALL pull_more(void *userdata, SDL_AudioStream *stream, int additional, int total)
{
    pull_state *p = (pull_state *)userdata;
    uint32_t want = additional > 0 ? (uint32_t)additional / MIX_FRAME_BYTES : 0u;
    RecompAudioEars now;
    const RecompAudioEars *ears;

    (void)total;
    pthread_mutex_lock(&p->lock);
    /* Placed by the head as it is now, where there is a pose for it. */
    ears = (p->count && want && ears_by_head(&p->ears, &now)) ? &now : &p->ears;
    while (want && p->count) {
        uint32_t n = want < p->count ? want : p->count, i;
        if (n > PULL_BLOCK)
            n = PULL_BLOCK;
        for (i = 0; i < n; i++)
            p->in[i] = p->fifo[(p->head + i) % p->cap];
        p->head = (p->head + n) % p->cap;
        p->count -= n;
        want -= n;
        if (p->ears.on) {
            ears_run(&p->st, ears, p->gain, p->hrtf, p->rate, p->in, p->out, n);
        } else {
            p->st.live = 0;
            for (i = 0; i < n; i++) {
                p->out[2u * i] = p->in[i] * p->gain[0];
                p->out[2u * i + 1u] = p->in[i] * p->gain[1];
            }
        }
        SDL_PutAudioStreamData(stream, p->out, (int)(n * MIX_FRAME_BYTES));
    }
    /* Let go of and played out: the resampler's last frames too. */
    if (p->released && !p->count && !p->flushed) {
        p->flushed = 1;
        SDL_FlushAudioStream(stream);
    }
    pthread_mutex_unlock(&p->lock);
}

static void retire_played(voice *v)
{
    uint64_t played = voice_played(v);

    while (v->queued && v->chunk_end[v->front] <= played) {
        v->front = (v->front + 1) % QUEUE_SIZE;
        v->queued--;
    }
}

/* Opens the device, on a host thread of its own (open_device_thread).
 *
 * Not on the caller's: the first submission comes from a guest thread inside
 * an HLE call, which holds the guest lock, and CoreAudio can take seconds to
 * open a device (15 s, then failure, has been seen) -- every other guest
 * thread and the vblank ISR would wait that long. Until the device is up,
 * submissions are refused (a stream offers them again; audio_output.h) and
 * there is no play position, so the streams run on their own clock, exactly
 * as before the first voice exists. */
static float g_open_gain;

/* The mix, after SDL has summed every voice and before the device: one place
 * for what the XAudio2 backend does on its mastering voice, and for the
 * diagnostics that need the finished sound.
 *
 *   - A limiter, on by default (RECOMP_AUDIO_LIMITER=0 for none), as the
 *     XAudio2 file's FXMasteringLimiter: unity below full scale, and above it
 *     the gain drops at once to the frame's peak and recovers over about
 *     6 ms (FXMASTERINGLIMITER_DEFAULT_RELEASE), instead of the hard clip SDL
 *     does when it converts the float mix. Rainbow Six 3's firefights summed
 *     past full scale and crackled.
 *   - RECOMP_AUDIO_METER=1: every five seconds, the peak, the frames past full
 *     scale before the limiter, and the frames that were silent.
 *   - RECOMP_AUDIO_CAPTURE=<file.wav>: the mix as heard (after the limiter),
 *     32-bit float WAV, for listening to or measuring a run that was muted.
 *   - RECOMP_MUTE: done here, by zeroing the mix after the capture and the
 *     meter, so a muted run's mix is still there to measure. The device still
 *     pulls every voice at its own rate, so play positions are unchanged.
 * Runs on SDL's audio thread. */
static int      g_post_muted, g_post_limit = 1, g_post_meter;
static float    g_limit_gain = 1.0f, g_limit_release = 1.0f;
static FILE    *g_capture;
static uint64_t g_capture_bytes;
static uint32_t g_capture_rate, g_capture_channels;
static uint64_t g_meter_frames, g_meter_over, g_meter_silent;
static uint32_t g_remade_rate, g_remade_mixed, g_remade_queued;
static double   g_cut_ms, g_drained_ms;      /* sound thrown away / played out at a stop */
static uint32_t g_cuts, g_drains;
static float    g_meter_peak;
static Uint64   g_meter_last;

static void capture_header(FILE *f, uint32_t rate, uint32_t channels, uint64_t bytes)
{
    uint32_t data = bytes > 0xFFFFFFF0u ? 0xFFFFFFF0u : (uint32_t)bytes;
    uint32_t riff = data + 36u, byte_rate = rate * channels * 4u, fmt_len = 16u;
    uint16_t fmt_tag = 3u, ch = (uint16_t)channels, align = (uint16_t)(channels * 4u), bits = 32u;

    fseek(f, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, f); fwrite(&riff, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f);
    fwrite(&fmt_len, 4, 1, f); fwrite(&fmt_tag, 2, 1, f); fwrite(&ch, 2, 1, f);
    fwrite(&rate, 4, 1, f); fwrite(&byte_rate, 4, 1, f); fwrite(&align, 2, 1, f);
    fwrite(&bits, 2, 1, f); fwrite("data", 1, 4, f); fwrite(&data, 4, 1, f);
    fseek(f, 0, SEEK_END);
}

static void SDLCALL postmix(void *userdata, const SDL_AudioSpec *spec, float *buffer, int buflen)
{
    int channels = spec->channels > 0 ? spec->channels : 2;
    int frames = buflen / (int)sizeof(float) / channels, i, c;

    (void)userdata;
    for (i = 0; i < frames; i++) {
        float *f = buffer + (size_t)i * channels, peak = 0.0f;

        for (c = 0; c < channels; c++) {
            float a = fabsf(f[c]);
            if (a > peak) peak = a;
        }
        if (peak > g_meter_peak) g_meter_peak = peak;
        if (peak > 1.0f) g_meter_over++;
        if (peak < 1e-6f) g_meter_silent++;
        if (g_post_limit) {
            float want = peak > 1.0f ? 1.0f / peak : 1.0f;
            if (want < g_limit_gain)
                g_limit_gain = want;                         /* at once */
            else
                g_limit_gain += (1.0f - g_limit_gain) * g_limit_release;
            if (g_limit_gain < 1.0f)
                for (c = 0; c < channels; c++)
                    f[c] *= g_limit_gain;
        }
    }
    g_meter_frames += (uint64_t)frames;
    if (g_capture) {
        if (!g_capture_rate) {
            g_capture_rate = (uint32_t)spec->freq;
            g_capture_channels = (uint32_t)channels;
            capture_header(g_capture, g_capture_rate, g_capture_channels, 0);
        }
        fwrite(buffer, 1, (size_t)buflen, g_capture);
        g_capture_bytes += (uint64_t)buflen;
    }
    if (g_post_meter) {
        Uint64 now = SDL_GetTicks();
        if (!g_meter_last) g_meter_last = now;
        if (now - g_meter_last >= 5000u) {
            fprintf(stderr, "[audio-output] meter: peak %.1f dBFS, %llu of %llu frames past full "
                    "scale before the limiter, %llu silent\n",
                    g_meter_peak > 0.0f ? 20.0 * log10((double)g_meter_peak) : -144.0,
                    (unsigned long long)g_meter_over, (unsigned long long)g_meter_frames,
                    (unsigned long long)g_meter_silent);
            g_meter_peak = 0.0f;
            g_meter_over = g_meter_frames = g_meter_silent = 0;
            g_meter_last = now;
            {
                /* Per voice, from submit(): buffers are slots 0-255, streams
                 * and the movie after them (audio_output.h). Read without the
                 * lock: counters for a report, not state. */
                uint32_t i, dry_b = 0, dry_s = 0, bad = 0, joins = 0, worst = 0, worst_slot = 0;
                uint32_t steps = 0, big = 0, levels = 0;
                for (i = 0; i < VOICE_COUNT; i++) {
                    voice *v = &g_voices[i];
                    if (i < 256u) dry_b += v->dry; else dry_s += v->dry;
                    bad += v->bad_joins;
                    joins += v->joins;
                    if (v->dry + v->bad_joins > worst) {
                        worst = v->dry + v->bad_joins;
                        worst_slot = i;
                    }
                    levels += v->level_steps;
                    v->level_steps = 0;
                    steps += v->gain_steps;
                    big += v->big_gain_steps;
                    v->dry = v->joins = v->bad_joins = 0;
                    v->gain_steps = v->big_gain_steps = 0;
                }
                fprintf(stderr, "[audio-output] gain changes between submissions: %u, %u of them "
                        "over half a dB, each applied at once; 3D level changes %u; voices "
                        "remade with sound still queued %u (%u for a new rate, %u mix on/off)\n",
                        steps, big, levels, g_remade_queued, g_remade_rate, g_remade_mixed);
                g_remade_queued = g_remade_rate = g_remade_mixed = 0;
                fprintf(stderr, "[audio-output] voices reset with sound queued: %u, %.0f ms cut; "
                        "stopped and played out: %u, %.0f ms\n", g_cuts, g_cut_ms, g_drains,
                        g_drained_ms);
                g_cuts = g_drains = 0;
                g_cut_ms = g_drained_ms = 0.0;
                fprintf(stderr, "[audio-output] voices: ran dry %u (buffers) %u (streams); "
                        "%u of %u joins between submissions jump; worst slot %u (%u)\n",
                        dry_b, dry_s, bad, joins, worst_slot, worst);
            }
        }
    }
    if (g_post_muted)
        memset(buffer, 0, (size_t)buflen);
}

static int postmix_install(SDL_AudioDeviceID dev, int muted)
{
    const char *limit = getenv("RECOMP_AUDIO_LIMITER");
    const char *meter = getenv("RECOMP_AUDIO_METER");
    const char *capture = getenv("RECOMP_AUDIO_CAPTURE");
    SDL_AudioSpec spec;
    int frames = 0;

    SDL_zero(spec);
    SDL_GetAudioDeviceFormat(dev, &spec, &frames);
    g_post_muted = muted;
    g_post_limit = !(limit && strcmp(limit, "0") == 0);
    g_post_meter = meter && *meter && strcmp(meter, "0") != 0;
    /* Recover over about 6 ms: e^(-1 / (6 ms * rate)) per frame. */
    g_limit_release = 1.0f - expf(-1.0f / (0.006f * (float)(spec.freq > 0 ? spec.freq : 48000)));
    if (capture && *capture) {
        g_capture = fopen(capture, "wb");
        fprintf(stderr, "[audio-output] capturing the mix to %s%s\n", capture,
                g_capture ? "" : " -- could not open it");
    }
    if (!SDL_SetAudioPostmixCallback(dev, postmix, NULL)) {
        fprintf(stderr, "[audio-output] no post-mix stage (%s): no limiter%s\n",
                SDL_GetError(), muted ? "; muting by the device gain" : "");
        return 0;
    }
    if (g_post_limit)
        fprintf(stderr, "[audio-output] limiter on the mix (RECOMP_AUDIO_LIMITER=0 for none)\n");
    return 1;
}

#ifndef _WIN32
void w32_thread_unpin(void);   /* win32_compat.h */
#endif

static void *open_device_thread(void *arg)
{
    SDL_AudioDeviceID dev;
    float gain = g_open_gain;
    const char *mute = getenv("RECOMP_MUTE");
    int muted = mute && *mute && strcmp(mute, "0") != 0;

    (void)arg;
#ifndef _WIN32
    /* Started from a guest thread: SDL's audio threads, which start from
     * this one, would share the guest's core (RECOMP_GUEST_ONE_CPU). */
    w32_thread_unpin();
#endif
    /* SDL's audio brings up its event subsystem, which would otherwise turn
     * SIGINT/SIGTERM into a quit event nobody reads (src/host/host_sdl.c). */
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        fprintf(stderr, "[audio-output] disabled operation=SDL_InitSubSystem error=%s\n",
                SDL_GetError());
        return NULL;
    }
    dev = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, NULL);
    if (!dev) {
        fprintf(stderr, "[audio-output] disabled operation=SDL_OpenAudioDevice error=%s\n",
                SDL_GetError());
        return NULL;
    }
    /* RECOMP_MUTE: silent, but everything else as usual -- the device runs
     * and pulls the voices at its own rate, so their play positions are the
     * ones an audible run would see (see the XAudio2 file). The gain is set
     * before the device is published, so nothing is ever bound to it unmuted,
     * and a device that cannot be muted is not used at all. */
    if (muted)
        fprintf(stderr, "[audio-output] RECOMP_MUTE: playing silently\n");
    if (!postmix_install(dev, muted) && muted)
        gain = 0.0f;                         /* no post-mix stage: mute the device */
    if (!SDL_SetAudioDeviceGain(dev, gain)) {
        fprintf(stderr, "[audio-output] disabled operation=SetAudioDeviceGain error=%s\n",
                SDL_GetError());
        SDL_CloseAudioDevice(dev);
        return NULL;
    }
    {
        SDL_AudioSpec spec;
        int frames = 0;

        SDL_zero(spec);
        SDL_GetAudioDeviceFormat(dev, &spec, &frames);
        g_out_channels = spec.channels >= 1 && spec.channels <= (int)RECOMP_FOLD_MAX_CHANNELS
                       ? (uint32_t)spec.channels : 2u;
        recomp_audio_fold_matrix(g_out_channels, g_fold);
        fprintf(stderr, "[audio-output] initialized backend=sdl3_%s master_gain=%.6f "
                "device=%d Hz %d ch, %d-frame buffer\n", SDL_GetCurrentAudioDriver(),
                (double)gain, spec.freq, spec.channels, frames);
    }
    {
        /* RECOMP_AUDIO_OPEN_DELAY_MS: publish the device that much later, so
         * a test can watch streams cross from their own clock to the
         * device's, as they do when a slow CoreAudio opens mid-run. */
        const char *delay = getenv("RECOMP_AUDIO_OPEN_DELAY_MS");
        if (delay && *delay && atoi(delay) > 0)
            SDL_Delay((Uint32)atoi(delay));
    }
    /* The native path's send bus, beside it (muted in its post-mix). */
    {
        SDL_AudioDeviceID bus = bus_open(gain);
        if (!bus)
            fprintf(stderr, "[audio-output] no reverb send bus (%s): the native path "
                    "plays dry\n", SDL_GetError());
        __atomic_store_n(&g_bus, bus, __ATOMIC_RELEASE);
    }
    pthread_mutex_lock(&g_lock);
    if (g_summary_printed) {                 /* shut down while this was opening */
        pthread_mutex_unlock(&g_lock);
        SDL_CloseAudioDevice(dev);
        return NULL;
    }
    __atomic_store_n(&g_device, dev, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

void recomp_audio_output_initialize(void)
{
    double gain = 1.0;
    const char *setting;
    pthread_t thread;
    pthread_attr_t attr;

    pthread_mutex_lock(&g_lock);
    if (g_attempted) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    g_attempted = 1;
    setting = getenv("RECOMP_AUDIO_GAIN");
    if (setting) {
        char *end;

        gain = strtod(setting, &end);
        if (end == setting || *end != '\0' || !isfinite(gain) || gain < 0.0 || gain > 1.0) {
            fprintf(stderr, "[audio-output] muted invalid RECOMP_AUDIO_GAIN (expected 0..1)\n");
            pthread_mutex_unlock(&g_lock);
            return;
        }
    }
    if (gain == 0.0) {
        fprintf(stderr, "[audio-output] muted RECOMP_AUDIO_GAIN=0\n");
        pthread_mutex_unlock(&g_lock);
        return;
    }
    g_open_gain = (float)gain;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&thread, &attr, open_device_thread, NULL) != 0)
        fprintf(stderr, "[audio-output] disabled operation=pthread_create\n");
    pthread_attr_destroy(&attr);
    pthread_mutex_unlock(&g_lock);
}

/* VR (src/vr): the headset's session has the focus. A device opened while
 * the app was in the background (the headset asleep as the game started)
 * was left paused on a Quest and never started again: the mixer ran and
 * Android's output sat in standby, so nothing was heard. Start it (and the
 * send bus) now; says which it was. */
void recomp_audio_output_wake(void)
{
    SDL_AudioDeviceID dev = __atomic_load_n(&g_device, __ATOMIC_ACQUIRE);
    SDL_AudioDeviceID bus = __atomic_load_n(&g_bus, __ATOMIC_ACQUIRE);

    if (dev) {
        int was = SDL_AudioDevicePaused(dev);
        if (!SDL_ResumeAudioDevice(dev))
            fprintf(stderr, "[audio-output] could not start the device: %s\n", SDL_GetError());
        else
            fprintf(stderr, "[audio-output] the device is playing (it was %s)\n",
                    was ? "paused" : "running");
    } else {
        fprintf(stderr, "[audio-output] no device open yet to start\n");
    }
    if (bus)
        SDL_ResumeAudioDevice(bus);
}

/* VR (src/vr): the game held while the VR menu is open. The device and the
 * send bus stop (what is queued waits) and start again when it closes. */
void recomp_audio_output_pause(int paused)
{
    SDL_AudioDeviceID dev = __atomic_load_n(&g_device, __ATOMIC_ACQUIRE);
    SDL_AudioDeviceID bus = __atomic_load_n(&g_bus, __ATOMIC_ACQUIRE);

    if (paused) {
        if (dev) SDL_PauseAudioDevice(dev);
        if (bus) SDL_PauseAudioDevice(bus);
    } else {
        if (dev) SDL_ResumeAudioDevice(dev);
        if (bus) SDL_ResumeAudioDevice(bus);
    }
}

void recomp_audio_output_shutdown(void)
{
    uint32_t i;

    recomp_audio_health_report();

    pthread_mutex_lock(&g_lock);
    if (g_summary_printed) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    for (i = 0; i < VOICE_COUNT; i++)
        destroy_voice(&g_voices[i]);
    for (i = 0; i < DRAINING_MAX; i++)
        if (g_draining[i]) {
            SDL_DestroyAudioStream(g_draining[i]);
            g_draining[i] = NULL;
            pull_free(g_draining_pull[i]);
            g_draining_pull[i] = NULL;
        }
    if (g_device)
        SDL_CloseAudioDevice(g_device);
    g_device = 0;
    if (g_bus)
        SDL_CloseAudioDevice(g_bus);
    g_bus = 0;
    if (g_capture) {
        capture_header(g_capture, g_capture_rate ? g_capture_rate : 48000u,
                       g_capture_channels ? g_capture_channels : 2u, g_capture_bytes);
        fclose(g_capture);
        g_capture = NULL;
    }
    g_attempted = 1;
    g_summary_printed = 1;
    fprintf(stderr, "[audio-output] summary submitted_buffers=%llu submitted_bytes=%llu "
            "nonzero_buffers=%llu dropped_buffers=%llu\n", g_submitted_buffers,
            g_submitted_bytes, g_nonzero_buffers, g_dropped_buffers);
    pthread_mutex_unlock(&g_lock);
}

/* The draining voices (g_draining) are freed by reap_draining once empty, from the callers' threads (never from SDL's audio
 * thread, which holds the device lock while it mixes). */
/* What a voice still holds, in milliseconds of its source. */
static double queued_ms(const voice *v)
{
    double pulled = (double)pull_waiting(v->pull);
    int q = v->stream ? SDL_GetAudioStreamQueued(v->stream) : 0;
    uint32_t frame = v->mixed ? MIX_FRAME_BYTES : v->channels * (v->bits_per_sample / 8u);
    if (q < 0)
        q = 0;
    if ((!q && !pulled) || !frame || !v->sample_rate)
        return 0.0;
    return ((double)q / frame + pulled) * 1000.0 / v->sample_rate;
}

/* Whether a voice still has sound to play: in a pull voice's wait, or in its stream. */
static int voice_holds(const voice *v)
{
    return pull_waiting(v->pull) > 0 || (v->stream && SDL_GetAudioStreamQueued(v->stream) > 0);
}

static void reap_draining(void)
{
    uint32_t i;
    for (i = 0; i < DRAINING_MAX; i++)
        if (g_draining[i] && pull_waiting(g_draining_pull[i]) == 0 &&
            SDL_GetAudioStreamQueued(g_draining[i]) <= 0) {
            SDL_DestroyAudioStream(g_draining[i]);
            g_draining[i] = NULL;
            pull_free(g_draining_pull[i]);
            g_draining_pull[i] = NULL;
        }
}

void recomp_audio_output_release_voice(uint32_t slot)
{
    static int drain = -1;
    voice *v;
    uint32_t i;

    if (slot >= VOICE_COUNT)
        return;
    if (drain < 0) {
        const char *e = getenv("RECOMP_AUDIO_DRAIN");      /* 0: cut, as before */
        drain = !(e && strcmp(e, "0") == 0);
    }
    if (!drain) {
        recomp_audio_output_reset_voice(slot);
        return;
    }
    pthread_mutex_lock(&g_lock);
    reap_draining();
    v = &g_voices[slot];
    if (v->stream && voice_holds(v)) {
        for (i = 0; i < DRAINING_MAX && g_draining[i]; i++)
            ;
        if (i == DRAINING_MAX) {
            g_cut_ms += queued_ms(v);
            g_cuts++;
        } else {
            g_drained_ms += queued_ms(v);
            g_drains++;
            /* The resampler's last frames too, then let it go. The slot's
             * counters restart, as after a reset. A pull voice tells SDL
             * its end itself, once its wait is empty (pull_more): flushed
             * now, what it gives after would start the resampler again. */
            if (v->pull) {
                pthread_mutex_lock(&v->pull->lock);
                v->pull->released = 1;
                pthread_mutex_unlock(&v->pull->lock);
            } else {
                SDL_FlushAudioStream(v->stream);
            }
            g_draining[i] = v->stream;
            g_draining_pull[i] = v->pull;
            v->stream = NULL;
            v->pull = NULL;
            /* Its send plays out with it, into the room. */
            for (i = 0; v->send && i < DRAINING_MAX && g_draining[i]; i++)
                ;
            if (v->send && i < DRAINING_MAX) {
                SDL_FlushAudioStream(v->send);
                g_draining[i] = v->send;
                v->send = NULL;
            }
        }
    }
    destroy_voice(v);
    pthread_mutex_unlock(&g_lock);
}

void recomp_audio_output_reset_voice(uint32_t slot)
{
    if (slot >= VOICE_COUNT)
        return;
    pthread_mutex_lock(&g_lock);
    if (g_voices[slot].stream && voice_holds(&g_voices[slot])) {
        g_cut_ms += queued_ms(&g_voices[slot]);
        g_cuts++;
    }
    destroy_voice(&g_voices[slot]);
    pthread_mutex_unlock(&g_lock);
}

void recomp_audio_output_set_mix(uint32_t slot, const RecompAudioMix *mix)
{
    slot_mix *m;

    if (slot >= VOICE_COUNT || !mix)
        return;
    pthread_mutex_lock(&g_lock);
    m = &g_mixes[slot];
    if (!m->set || memcmp(&m->mix, mix, sizeof m->mix) != 0) {
        RecompAudioMix eff;
        m->mix = *mix;
        m->set = 1;
        if (++m->generation == 0)
            m->generation = 1;
        /* A pull voice hears it from the next block the device takes, not
         * from the next submission. */
        if (g_voices[slot].pull && effective_mix(slot, g_voices[slot].channels, &eff))
            pull_publish(g_voices[slot].pull, &eff, ramp_3d() ? g_voices[slot].vol : 1.0f);
    }
    pthread_mutex_unlock(&g_lock);
}

int recomp_audio_output_hrtf_ready(void)
{
    return recomp_hrtf_present();
}

void recomp_audio_output_route(uint32_t slot, uint32_t key)
{
    if (slot >= VOICE_COUNT)
        return;
    pthread_mutex_lock(&g_lock);
    if (g_mixes[slot].route != key) {
        g_mixes[slot].route = key;
        if (++g_mixes[slot].generation == 0)
            g_mixes[slot].generation = 1;
    }
    pthread_mutex_unlock(&g_lock);
}

void recomp_audio_output_set_submix(uint32_t key, uint32_t channels, const RecompAudioMix *mix,
                                    int32_t volume_hundredth_db)
{
    submix *sub = NULL;
    uint32_t i;

    if (!key || !mix)
        return;
    pthread_mutex_lock(&g_lock);
    for (i = 0; i < SUBMIXES && !sub; i++)
        if (g_submixes[i].key == key) sub = &g_submixes[i];
    for (i = 0; i < SUBMIXES && !sub; i++)
        if (!g_submixes[i].key) sub = &g_submixes[i];
    if (sub) {
        sub->key = key;
        sub->channels = channels == 1u ? 1u : 2u;
        sub->mix = *mix;
        sub->gain = volume_hundredth_db <= -10000 ? 0.0f
                  : powf(10.0f, (float)(volume_hundredth_db > 0 ? 0 : volume_hundredth_db) / 2000.0f);
        /* What is routed here mixes anew. */
        for (i = 0; i < VOICE_COUNT; i++)
            if (g_mixes[i].route == key && ++g_mixes[i].generation == 0)
                g_mixes[i].generation = 1;
    }
    pthread_mutex_unlock(&g_lock);
}

/* The room (audio_reverb.c), twice: the APU path's stream runs its reverb
 * send (mix bin 10) through g_reverb, and the native path's voices' sends
 * reach g_bus_reverb through the send bus (bus_postmix). */
static RecompReverb *g_reverb;
static RecompI3dl2   g_room;
static int           g_room_set;

void recomp_audio_output_set_reverb(const RecompI3dl2 *room)
{
    static int said;
    pthread_mutex_lock(&g_lock);
    g_room_set = room != NULL;
    if (room)
        g_room = *room;
    if (g_reverb)
        recomp_reverb_set_room(g_reverb, room);
    pthread_mutex_unlock(&g_lock);
    /* The native path's room (the bus). */
    pthread_mutex_lock(&g_bus_lock);
    if (!g_bus_reverb && room && room->room > -10000) {
        SDL_AudioSpec spec;
        int frames = 0;
        SDL_zero(spec);
        if (g_bus)
            SDL_GetAudioDeviceFormat(g_bus, &spec, &frames);
        g_bus_reverb = recomp_reverb_create(spec.freq > 0 ? (uint32_t)spec.freq : 48000u);
    }
    if (g_bus_reverb)
        recomp_reverb_set_room(g_bus_reverb, room);
    __atomic_store_n(&g_bus_room, recomp_reverb_active(g_bus_reverb), __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_bus_lock);
    if (room && room->room > -10000 && !said) {
        said = 1;
        fprintf(stderr, "[audio-output] I3DL2 room %d, decay %.2f s: reverb on %s\n",
                room->room, (double)room->decay_time,
                g_bus ? "the native path's send bus and the APU path's stream"
                      : "the APU path's stream (no send bus: the native path plays dry)");
    }
}

void recomp_audio_output_clear_mix(uint32_t slot)
{
    if (slot >= VOICE_COUNT)
        return;
    pthread_mutex_lock(&g_lock);
    g_mixes[slot].set = 0;
    pthread_mutex_unlock(&g_lock);
}

int recomp_audio_output_position(uint32_t slot, uint64_t *played_bytes,
                                 uint32_t *queued_buffers)
{
    voice *v;

    if (slot >= VOICE_COUNT)
        return 0;
    pthread_mutex_lock(&g_lock);
    v = &g_voices[slot];
    if (!g_device || !v->stream) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    retire_played(v);
    if (played_bytes)
        *played_bytes = voice_played(v);
    if (queued_buffers)
        *queued_buffers = v->queued;
    pthread_mutex_unlock(&g_lock);
    return 1;
}

int recomp_audio_output_submit(uint32_t slot, const uint8_t *pcm, uint32_t bytes,
                               uint32_t sample_rate, uint32_t channels,
                               uint32_t bits_per_sample, int32_t volume_hundredth_db)
{
    uint32_t block_align, i;
    voice *v;
    float gain;
    int mixed_now = 0;
    RecompAudioMix eff;
    int nonzero = 0;
    const uint8_t silence = bits_per_sample == 8 ? 0x80 : 0;

    recomp_audio_output_initialize();
    /* Read outside the lock: g_device is published once, by the opening
     * thread, with release order; 0 until then (refused, offered again). */
    if (!__atomic_load_n(&g_device, __ATOMIC_ACQUIRE) || bytes == 0)
        return 0;
    pthread_mutex_lock(&g_lock);
    if (slot >= VOICE_COUNT || !pcm || bytes > MAX_BUFFER ||
        sample_rate < MIN_RATE || sample_rate > MAX_RATE ||
        (channels != 1 && channels != 2) ||
        (bits_per_sample != 8 && bits_per_sample != 16)) {
        drop_buffer(slot, "invalid-pcm");
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    block_align = channels * (bits_per_sample / 8);
    if (bytes % block_align != 0) {
        drop_buffer(slot, "partial-frame");
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    reap_draining();
    v = &g_voices[slot];
    {
        RecompAudioMix probe;
        if (effective_mix(slot, channels, &probe)) {
            eff = probe;
        } else {
            /* No mix: the channels to the front speakers at full level, as
             * SDL's own mono and stereo conversions put them. Every voice
             * is mixed here, so a mix being set or cleared never changes
             * the stream's format. */
            memset(&eff, 0, sizeof eff);
            eff.ratio = 1.0f;
            eff.levels[0][RECOMP_SPEAKER_FRONT_LEFT] = 1.0f;
            if (channels == 2u)
                eff.levels[1][RECOMP_SPEAKER_FRONT_RIGHT] = 1.0f;
            else
                eff.levels[0][RECOMP_SPEAKER_FRONT_RIGHT] = 1.0f;
        }
        mixed_now = 1;
    }
    if (v->stream && (v->sample_rate != sample_rate || v->channels != channels ||
                      v->bits_per_sample != bits_per_sample ||
                      v->mixed != mixed_now)) {
        if (g_post_meter && SDL_GetAudioStreamQueued(v->stream) > 0)
            g_remade_rate += v->sample_rate != sample_rate,
            g_remade_mixed += v->mixed != mixed_now,
            g_remade_queued++;
        destroy_voice(v);
    }
    if (!v->stream) {
        SDL_AudioSpec src;

        src.format = bits_per_sample == 8 ? SDL_AUDIO_U8 : SDL_AUDIO_S16LE;
        src.channels = (int)channels;
        src.freq = (int)sample_rate;
        if (mixed_now) {
            src.format = SDL_AUDIO_F32;
            src.channels = (int)g_out_channels;   /* folded: audio_speakers.h */
        }
        v->stream = SDL_CreateAudioStream(&src, NULL);
        /* The head model on from the start: heard as the device takes it. */
        if (v->stream && mixed_now && channels == 1u && g_out_channels == 2u && eff.ears.on) {
            v->pull = pull_new(sample_rate);
            if (v->pull && !SDL_SetAudioStreamGetCallback(v->stream, pull_more, v->pull)) {
                pull_free(v->pull);
                v->pull = NULL;
            }
        }
        if (!v->stream || !SDL_BindAudioStream(g_device, v->stream)) {
            fprintf(stderr, "[audio-output] voice %u: %s\n", slot, SDL_GetError());
            destroy_voice(v);
            drop_buffer(slot, "create-voice");
            pthread_mutex_unlock(&g_lock);
            return 0;
        }
        v->sample_rate = sample_rate;
        v->channels = channels;
        v->bits_per_sample = bits_per_sample;
        v->mixed = mixed_now;
        g_mixes[slot].send_live = 0;    /* a new sound: its send starts where it is */
    }
    if (v->mixed && v->mix_applied != g_mixes[slot].generation) {
        float ratio = eff.ratio;
        if (!(ratio >= 1.0f / MAX_RATIO)) ratio = 1.0f / MAX_RATIO;
        if (ratio > MAX_RATIO) ratio = MAX_RATIO;
        SDL_SetAudioStreamFrequencyRatio(v->stream, ratio);
        if (v->send)
            SDL_SetAudioStreamFrequencyRatio(v->send, ratio);
        v->mix_applied = g_mixes[slot].generation;
    }

    if (volume_hundredth_db < -10000)
        volume_hundredth_db = -10000;
    if (volume_hundredth_db > 0)
        volume_hundredth_db = 0;
    gain = volume_hundredth_db == -10000 ? 0.0f : powf(10.0f, (float)volume_hundredth_db / 2000.0f);
    if (g_post_meter && v->submitted && gain != v->last_gain) {
        v->gain_steps++;
        if (fabsf(gain - v->last_gain) > 0.06f * (gain > v->last_gain ? gain : v->last_gain) + 1e-4f)
            v->big_gain_steps++;     /* more than about half a dB */
    }
    v->last_gain = gain;
    /* A pull voice's volume glides with its ears' levels (ramp_3d): SDL's
     * gain is then 1, and pull_publish carries it. */
    v->vol = gain;
    SDL_SetAudioStreamGain(v->stream, v->pull && ramp_3d() ? 1.0f : gain);

    /* A send stream once the voice sends to a room, started as far behind
     * as the voice has queued so the two line up. */
    if (!v->send && g_bus && __atomic_load_n(&g_bus_room, __ATOMIC_ACQUIRE) &&
        (eff.reverb[0] > 0.0f || eff.reverb[1] > 0.0f)) {
        SDL_AudioSpec ss;
        ss.format = SDL_AUDIO_F32;
        ss.channels = (int)g_out_channels;
        ss.freq = (int)sample_rate;
        v->send = SDL_CreateAudioStream(&ss, NULL);
        if (v->send && SDL_BindAudioStream(g_bus, v->send)) {
            int q = (int)(pull_waiting(v->pull) * MIX_FRAME_BYTES) + SDL_GetAudioStreamQueued(v->stream);
            static float zeros[4096];
            SDL_SetAudioStreamFrequencyRatio(v->send, SDL_GetAudioStreamFrequencyRatio(v->stream));
            while (q > 0) {
                int chunk = q < (int)sizeof zeros ? q : (int)sizeof zeros;
                SDL_PutAudioStreamData(v->send, zeros, chunk);
                q -= chunk;
            }
        } else if (v->send) {
            SDL_DestroyAudioStream(v->send);
            v->send = NULL;
        }
    }
    if (v->send)
        SDL_SetAudioStreamGain(v->send, gain);

    retire_played(v);
    if (g_post_meter && v->submitted && !voice_holds(v))
        v->dry++;
    if (g_post_meter && bits_per_sample == 16 && bytes >= 4u * channels) {
        const int16_t *p16 = (const int16_t *)pcm;
        if (v->have_tail) {
            /* The first sample against the line through the last two. A
             * join is bad when it misses by more than a quarter of full
             * scale and by more than four times the step before it. */
            int predicted = 2 * v->tail[1] - v->tail[0];
            int miss = abs((int)p16[0] - predicted);
            int step = abs((int)v->tail[1] - (int)v->tail[0]);
            v->joins++;
            if (miss > 8192 && miss > 4 * step + 256)
                v->bad_joins++;
        }
        v->tail[0] = p16[bytes / 2u - 2u * channels];
        v->tail[1] = p16[bytes / 2u - channels];
        v->have_tail = 1;
    }
    if (v->queued == QUEUE_SIZE) {
        drop_buffer(slot, "queue-full");
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    if (v->mixed && g_post_meter) {
        uint32_t c2, s2;
        int changed = 0;
        for (c2 = 0; c2 < 2u; c2++)
            for (s2 = 0; s2 < RECOMP_SPEAKERS; s2++) {
                float a = v->last_levels[c2][s2], b2 = eff.levels[c2][s2];
                if (fabsf(a - b2) > 0.06f * (a > b2 ? a : b2) + 1e-3f)
                    changed = 1;
                v->last_levels[c2][s2] = b2;
            }
        v->level_steps += (uint32_t)changed;
    }
    if (v->mixed && v->pull) {
        /* Heard later, by the ears as they are then (pull_more). */
        uint32_t out_bytes = 0;
        float *send = NULL;
        const float *mono = mix_pcm(&g_mixes[slot], &eff, pcm, bytes, channels,
                                    bits_per_sample, sample_rate, &out_bytes,
                                    v->send ? &send : NULL, 1);
        pull_publish(v->pull, &eff, ramp_3d() ? gain : 1.0f);
        if (!mono || !pull_append(v->pull, mono, out_bytes / 4u)) {
            drop_buffer(slot, "submit");
            pthread_mutex_unlock(&g_lock);
            return 0;
        }
        if (v->send && send)
            SDL_PutAudioStreamData(v->send, send, (int)(out_bytes / 4u * MIX_FRAME_BYTES));
    } else if (v->mixed) {
        uint32_t out_bytes = 0;
        float *send = NULL;
        const float *frames = mix_pcm(&g_mixes[slot], &eff, pcm, bytes, channels,
                                      bits_per_sample, sample_rate, &out_bytes,
                                      v->send ? &send : NULL, 0);
        if (!frames || !SDL_PutAudioStreamData(v->stream, frames, (int)out_bytes)) {
            drop_buffer(slot, "submit");
            pthread_mutex_unlock(&g_lock);
            return 0;
        }
        if (v->send && send)
            SDL_PutAudioStreamData(v->send, send, (int)out_bytes);
    } else if (!SDL_PutAudioStreamData(v->stream, pcm, (int)bytes)) {
        drop_buffer(slot, "submit");
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    v->submitted += bytes;
    v->chunk_end[(v->front + v->queued) % QUEUE_SIZE] = v->submitted;
    v->queued++;
    ++g_submitted_buffers;
    g_submitted_bytes += bytes;
    for (i = 0; i < bytes && !nonzero; ++i)
        nonzero = pcm[i] != silence;
    if (nonzero)
        ++g_nonzero_buffers;
    if (g_submitted_buffers == 1 || (nonzero && !g_reported_nonzero[slot]))
        fprintf(stderr, "[audio-output] submitted slot=%u bytes=%u rate=%u channels=%u "
                "bits=%u nonzero=%u gain=%.6f\n", slot, bytes, sample_rate, channels,
                bits_per_sample, nonzero ? 1u : 0u, (double)gain);
    if (nonzero)
        g_reported_nonzero[slot] = 1;
    pthread_mutex_unlock(&g_lock);
    recomp_audio_health_sound(slot, slot >= 256u, nonzero);
    return 1;
}

/* ── The APU path's stream (audio_output.h, recomp_audio_output_mix_*) ──
 *
 * One SDL stream in the device's layout, fed the speaker stage's frames
 * folded with g_fold, so the APU path and the native path put a sound at the
 * same level. The reverb send (the last channel) is not played yet: SDL has
 * no reverb of its own. */
static SDL_AudioStream *g_mix_stream;
static uint32_t         g_mix_rate;
static float           *g_mix_buf;
static uint32_t         g_mix_cap;

int recomp_audio_output_mix_submit(const float *frames, uint32_t count, uint32_t rate)
{
    uint32_t n, f, k, s, need;

    recomp_audio_output_initialize();
    if (!__atomic_load_n(&g_device, __ATOMIC_ACQUIRE) || !frames || !count ||
        rate < MIN_RATE || rate > MAX_RATE)
        return 0;
    pthread_mutex_lock(&g_lock);
    n = g_out_channels;
    if (!g_mix_stream || g_mix_rate != rate) {
        SDL_AudioSpec src;
        if (g_mix_stream)
            SDL_DestroyAudioStream(g_mix_stream);
        src.format = SDL_AUDIO_F32;
        src.channels = (int)n;
        src.freq = (int)rate;
        g_mix_stream = SDL_CreateAudioStream(&src, NULL);
        if (!g_mix_stream || !SDL_BindAudioStream(g_device, g_mix_stream)) {
            fprintf(stderr, "[audio-output] APU stream: %s\n", SDL_GetError());
            if (g_mix_stream)
                SDL_DestroyAudioStream(g_mix_stream);
            g_mix_stream = NULL;
            pthread_mutex_unlock(&g_lock);
            recomp_audio_health_refused();
            return 0;
        }
        g_mix_rate = rate;
        fprintf(stderr, "[audio-output] APU stream: %u Hz, folded onto %u channel(s)\n",
                rate, n);
    }
    need = count * n * (uint32_t)sizeof(float);
    if (need > g_mix_cap) {
        float *grown = (float *)realloc(g_mix_buf, need);
        if (!grown) {
            pthread_mutex_unlock(&g_lock);
            recomp_audio_health_refused();
            return 0;
        }
        g_mix_buf = grown;
        g_mix_cap = need;
    }
    for (f = 0; f < count; f++) {
        const float *in = frames + (size_t)f * RECOMP_MIX_CHANNELS;
        float *o = g_mix_buf + (size_t)f * n;
        for (k = 0; k < n; k++) {
            float v = 0.0f;
            for (s = 0; s < RECOMP_SPEAKERS; s++)
                v += in[s] * g_fold[s][k];
            o[k] = v;
        }
    }
    /* The reverb send, through the room, into the front pair (both halves
     * into a mono device). */
    if (!g_reverb && g_room_set) {
        g_reverb = recomp_reverb_create(rate);
        if (g_reverb)
            recomp_reverb_set_room(g_reverb, &g_room);
    }
    if (recomp_reverb_active(g_reverb)) {
        if (n >= 2) {
            recomp_reverb_process(g_reverb, frames + RECOMP_SPEAKERS, RECOMP_MIX_CHANNELS,
                                  g_mix_buf, g_mix_buf + 1, n, count);
        } else {
            static float wet[2 * 512];
            uint32_t done = 0;
            while (done < count) {
                uint32_t chunk = count - done < 512u ? count - done : 512u;
                memset(wet, 0, sizeof wet);
                recomp_reverb_process(g_reverb,
                                      frames + (size_t)done * RECOMP_MIX_CHANNELS + RECOMP_SPEAKERS,
                                      RECOMP_MIX_CHANNELS, wet, wet + 1, 2, chunk);
                for (f = 0; f < chunk; f++)
                    g_mix_buf[done + f] += 0.70710678f * (wet[2 * f] + wet[2 * f + 1]);
                done += chunk;
            }
        }
    }
    if (!SDL_PutAudioStreamData(g_mix_stream, g_mix_buf, (int)need)) {
        pthread_mutex_unlock(&g_lock);
        recomp_audio_health_refused();
        return 0;
    }
    pthread_mutex_unlock(&g_lock);
    return 1;
}

int recomp_audio_output_mix_queued_ms(void)
{
    int q, ms;

    if (!__atomic_load_n(&g_device, __ATOMIC_ACQUIRE))
        return -1;
    pthread_mutex_lock(&g_lock);
    if (!g_mix_stream || !g_mix_rate) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    q = SDL_GetAudioStreamQueued(g_mix_stream);
    ms = q > 0 ? (int)((int64_t)q / (int64_t)(g_out_channels * sizeof(float)) * 1000 /
                       (int64_t)g_mix_rate)
               : 0;
    pthread_mutex_unlock(&g_lock);
    return ms;
}
