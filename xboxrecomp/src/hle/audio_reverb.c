/* An I3DL2 room reverb: see audio_reverb.h. */
#include "audio_reverb.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define LINES      8
#define ALLPASSES  4
#define TAPS       6
#define MAX_PRE_S  0.45          /* reflections_delay 0.3 + reverb_delay 0.1, and slack */

/* Line lengths in ms at full density: mutually prime-ish, so the echoes
 * do not pile up on one period. Scaled down to half at density 0. */
static const float k_line_ms[LINES] = { 29.7f, 37.1f, 41.1f, 43.7f, 47.9f, 53.3f, 59.9f, 67.7f };
static const float k_ap_ms[ALLPASSES] = { 4.77f, 3.59f, 2.73f, 1.73f };
/* Early reflections: times as multiples of reflections_delay, and sides. */
static const float k_tap_at[TAPS]  = { 1.00f, 1.19f, 1.43f, 1.71f, 2.03f, 2.37f };
static const float k_tap_side[TAPS] = { 1.0f, -1.0f, 0.8f, -0.8f, 0.6f, -0.6f };

/* A new room is glided to, never jumped to: a title that moves from one
 * room to the next sets a new room every frame of its crossfade, and each
 * set jumping the levels, the feedback or the delay taps is a click.
 *
 *   levels   (the wet levels, the room's HF cut, the allpasses' coefficient,
 *            each line's feedback and damping): one pole per sample toward
 *            the new value, GAIN_TAU_S, so a frame's step becomes a ramp.
 *            Each line's feedback stays below 1 all the way, so the network
 *            stays stable while it moves.
 *   delays   (the early reflection taps, the start of the tail, each line's
 *            length): read between samples (linear), and moved one pole per
 *            sample toward the new length with DELAY_TAU_S, but never faster
 *            than DELAY_MAX_RATE samples per sample: a moving read is heard
 *            as a pitch bend of that much (1/16, about a semitone at worst,
 *            on the echo only), never as a jump. A delay from 10 to 30 ms
 *            settles in about half a second.
 *
 * While nothing moves the per-sample glide is skipped. A room turned off
 * (NULL or -10000) fades its wet sound out the same way, and the reverb goes
 * quiet (its state cleared) once that has faded; the next room then starts
 * at its own settings with nothing to glide from. */
#define GAIN_TAU_S      0.03f
#define DELAY_TAU_S     0.15f
#define DELAY_MAX_RATE  0.0625f
#define GAIN_SETTLED    1.0e-5f
#define DELAY_SETTLED   0.01f       /* samples */
#define WET_GONE        1.0e-5f

/* The levels, as one array so they glide in one loop. */
enum {
    G_EARLY,                         /* room x reflections */
    G_LATE,                          /* room x reverb */
    G_HF_COEF, G_HF_GAIN,            /* the room's HF cut: one pole at hf_reference */
    G_AP,                            /* the allpasses' coefficient */
    G_FB,                            /* each line's DC gain... */
    G_DAMP = G_FB + LINES,           /* ...and one-pole damping */
    G_COUNT = G_DAMP + LINES
};
/* The delays, in samples back (fractional). */
enum {
    D_TAP,
    D_LATE = D_TAP + TAPS,
    D_LINE,
    D_COUNT = D_LINE + LINES
};

typedef struct { float *buf; uint32_t len, pos; } Delay;

struct RecompReverb {
    uint32_t rate;
    int      active;                 /* processing: a room, or its fading wet sound */
    int      room_on;                /* a room is set (not off) */
    int      fresh;                  /* nothing to glide from: the next room is taken at once */
    int      moving;                 /* something is still gliding */
    float    k_gain, k_delay;
    float    g[G_COUNT], g_to[G_COUNT];
    float    d[D_COUNT], d_to[D_COUNT];
    uint32_t ap_len[ALLPASSES];
    /* State. */
    float    hf_state;
    Delay    pre, line[LINES], ap[ALLPASSES];
    float    damp_state[LINES];
};

static int delay_init(Delay *d, uint32_t len)
{
    d->buf = (float *)calloc(len ? len : 1u, sizeof(float));
    d->len = len ? len : 1u;
    d->pos = 0;
    return d->buf != NULL;
}

static float delay_read(const Delay *d, uint32_t back)
{
    uint32_t i = d->pos + d->len - (back % d->len);
    return d->buf[i % d->len];
}

/* `back` samples back, between samples by linear interpolation; kept within
 * 1..len-1 so both samples read exist. */
static float delay_read_frac(const Delay *d, float back)
{
    uint32_t i, at, before;
    float f;
    if (!(back >= 1.0f)) back = 1.0f;
    if (back > (float)(d->len - 1u)) back = (float)(d->len - 1u);
    i = (uint32_t)back;
    f = back - (float)i;
    at = d->pos + d->len - i;
    if (at >= d->len) at -= d->len;
    before = at ? at - 1u : d->len - 1u;
    return d->buf[at] + f * (d->buf[before] - d->buf[at]);
}

static void delay_write(Delay *d, float v)
{
    d->buf[d->pos] = v;
    d->pos = (d->pos + 1u) % d->len;
}

static void delay_clear(Delay *d)
{
    memset(d->buf, 0, sizeof(float) * d->len);
    d->pos = 0;
}

static float mb_to_gain(float mb) { return mb <= -10000.0f ? 0.0f : powf(10.0f, mb / 2000.0f); }

RecompReverb *recomp_reverb_create(uint32_t rate)
{
    RecompReverb *r = (RecompReverb *)calloc(1, sizeof *r);
    uint32_t i;
    if (!r)
        return NULL;
    r->rate = rate ? rate : 48000u;
    r->fresh = 1;
    r->k_gain = 1.0f - expf(-1.0f / (GAIN_TAU_S * (float)r->rate));
    r->k_delay = 1.0f - expf(-1.0f / (DELAY_TAU_S * (float)r->rate));
    /* Two samples of slack past the longest delay, for the read between two. */
    if (!delay_init(&r->pre, (uint32_t)(MAX_PRE_S * r->rate) + 3u))
        goto fail;
    for (i = 0; i < LINES; i++)
        if (!delay_init(&r->line[i], (uint32_t)(k_line_ms[i] * 0.001f * r->rate) + 3u))
            goto fail;
    for (i = 0; i < ALLPASSES; i++)
        if (!delay_init(&r->ap[i], (uint32_t)(k_ap_ms[i] * 0.001f * r->rate) + 1u))
            goto fail;
    for (i = 0; i < ALLPASSES; i++)
        r->ap_len[i] = r->ap[i].len;
    return r;
fail:
    recomp_reverb_destroy(r);
    return NULL;
}

void recomp_reverb_destroy(RecompReverb *r)
{
    uint32_t i;
    if (!r)
        return;
    free(r->pre.buf);
    for (i = 0; i < LINES; i++) free(r->line[i].buf);
    for (i = 0; i < ALLPASSES; i++) free(r->ap[i].buf);
    free(r);
}

int recomp_reverb_active(const RecompReverb *r) { return r && r->active; }

void recomp_reverb_set_room(RecompReverb *r, const RecompI3dl2 *room)
{
    float fs, decay, decay_hf, density, room_gain, refl_delay, rev_delay, w;
    uint32_t i;

    if (!r)
        return;
    if (!room || room->room <= -10000) {
        /* Off: the wet sound fades out (recomp_reverb_process), the rest
         * stays where it is. */
        r->room_on = 0;
        r->g_to[G_EARLY] = r->g_to[G_LATE] = 0.0f;
        if (r->active)
            r->moving = 1;
        return;
    }
    fs = (float)r->rate;
    room_gain = mb_to_gain((float)room->room);
    r->g_to[G_EARLY] = room_gain * mb_to_gain((float)room->reflections);
    r->g_to[G_LATE] = room_gain * mb_to_gain((float)room->reverb);

    /* The room's HF level at hf_reference: a one-pole lowpass at that
     * frequency, with the rest scaled by room_hf. */
    w = 2.0f * 3.14159265f * fminf(fmaxf(room->hf_reference, 20.0f), 20000.0f) / fs;
    r->g_to[G_HF_COEF] = expf(-w);
    r->g_to[G_HF_GAIN] = mb_to_gain((float)room->room_hf);

    refl_delay = fminf(fmaxf(room->reflections_delay, 0.0f), 0.3f);
    rev_delay = fminf(fmaxf(room->reverb_delay, 0.0f), 0.1f);
    for (i = 0; i < TAPS; i++) {
        float t = refl_delay * k_tap_at[i];
        if (t > (float)MAX_PRE_S - 0.01f) t = (float)MAX_PRE_S - 0.01f;
        r->d_to[D_TAP + i] = t * fs + 1.0f;
    }
    r->d_to[D_LATE] = (refl_delay + rev_delay) * fs + 1.0f;

    /* Late reverb: each line's gain makes a 60 dB decay in decay_time, and
     * its one-pole damping makes the top end decay in decay_time x
     * decay_hf_ratio (Jot's absorptive delay network). */
    decay = fminf(fmaxf(room->decay_time, 0.1f), 20.0f);
    decay_hf = decay * fminf(fmaxf(room->decay_hf_ratio, 0.1f), 2.0f);
    density = fminf(fmaxf(room->density, 0.0f), 100.0f) / 100.0f;
    for (i = 0; i < LINES; i++) {
        float len_s = k_line_ms[i] * 0.001f * (0.5f + 0.5f * density);
        float g = powf(10.0f, -3.0f * len_s / decay);
        float g_hf = powf(10.0f, -3.0f * len_s / decay_hf);
        float len = len_s * fs, damp;
        if (len < 1.0f) len = 1.0f;
        if (len > (float)(r->line[i].len - 2u)) len = (float)(r->line[i].len - 2u);
        r->d_to[D_LINE + i] = len;
        r->g_to[G_FB + i] = g;
        damp = (g - g_hf) / (g + g_hf);                /* 0 when the two decays agree */
        r->g_to[G_DAMP + i] = damp < 0.0f ? 0.0f : damp; /* no brighter-than-DC tails */
    }
    r->g_to[G_AP] = 0.3f + 0.4f * fminf(fmaxf(room->diffusion, 0.0f), 100.0f) / 100.0f;

    if (r->fresh) {
        /* Nothing heard yet, nothing in the lines: the room as it is. */
        memcpy(r->g, r->g_to, sizeof r->g);
        memcpy(r->d, r->d_to, sizeof r->d);
        r->fresh = 0;
        r->moving = 0;
    } else {
        r->moving = 1;
    }
    r->room_on = 1;
    r->active = 1;
}

/* One sample's glide of everything still moving (above). */
static void glide(RecompReverb *r)
{
    uint32_t k;
    for (k = 0; k < G_COUNT; k++)
        r->g[k] += r->k_gain * (r->g_to[k] - r->g[k]);
    for (k = 0; k < D_COUNT; k++) {
        float step = r->k_delay * (r->d_to[k] - r->d[k]);
        if (step > DELAY_MAX_RATE) step = DELAY_MAX_RATE;
        if (step < -DELAY_MAX_RATE) step = -DELAY_MAX_RATE;
        r->d[k] += step;
    }
}

/* After a block: whether the glide has arrived (then it is put exactly on
 * the target and stops), and whether a room turned off has faded out. */
static void settle(RecompReverb *r)
{
    uint32_t k, i;
    int moving = 0;
    for (k = 0; k < G_COUNT && !moving; k++)
        moving = fabsf(r->g_to[k] - r->g[k]) > GAIN_SETTLED;
    for (k = 0; k < D_COUNT && !moving; k++)
        moving = fabsf(r->d_to[k] - r->d[k]) > DELAY_SETTLED;
    if (!moving) {
        memcpy(r->g, r->g_to, sizeof r->g);
        memcpy(r->d, r->d_to, sizeof r->d);
    }
    r->moving = moving;
    if (!r->room_on && r->g[G_EARLY] < WET_GONE && r->g[G_LATE] < WET_GONE) {
        r->active = 0;
        r->moving = 0;
        r->fresh = 1;
        r->hf_state = 0.0f;
        delay_clear(&r->pre);
        for (i = 0; i < LINES; i++) {
            delay_clear(&r->line[i]);
            r->damp_state[i] = 0.0f;
        }
        for (i = 0; i < ALLPASSES; i++)
            delay_clear(&r->ap[i]);
    }
}

void recomp_reverb_process(RecompReverb *r, const float *in, uint32_t in_stride,
                           float *out_l, float *out_r, uint32_t out_stride,
                           uint32_t count)
{
    uint32_t n, i;
    if (!r || !r->active)
        return;
    for (n = 0; n < count; n++) {
        float x = in[(size_t)n * in_stride];
        float lp, early_l = 0.0f, early_r = 0.0f, late_in, late_l = 0.0f, late_r = 0.0f;
        float out[LINES], sum = 0.0f, ap = r->g[G_AP];

        if (r->moving) {
            glide(r);
            ap = r->g[G_AP];
        }

        /* The room's HF cut. */
        r->hf_state = (1.0f - r->g[G_HF_COEF]) * x + r->g[G_HF_COEF] * r->hf_state;
        lp = r->hf_state;
        x = lp + r->g[G_HF_GAIN] * (x - lp);
        delay_write(&r->pre, x);

        /* Early reflections. */
        for (i = 0; i < TAPS; i++) {
            float t = delay_read_frac(&r->pre, r->d[D_TAP + i]) * (1.0f / TAPS);
            if (k_tap_side[i] > 0) { early_l += t * k_tap_side[i]; early_r += t * (1.0f - k_tap_side[i]); }
            else                   { early_r += t * -k_tap_side[i]; early_l += t * (1.0f + k_tap_side[i]); }
        }

        /* Into the tail, through the diffusing allpasses. */
        late_in = delay_read_frac(&r->pre, r->d[D_LATE]);
        for (i = 0; i < ALLPASSES; i++) {
            float d = delay_read(&r->ap[i], r->ap_len[i]);
            float v = late_in + ap * d;
            delay_write(&r->ap[i], v);
            late_in = d - ap * v;
        }

        /* The delay network: read each line, damp it, mix through an
         * 8x8 Householder matrix (out - 2/N * sum), feed back with the input. */
        for (i = 0; i < LINES; i++) {
            float v = delay_read_frac(&r->line[i], r->d[D_LINE + i]);
            float damp = r->g[G_DAMP + i];
            r->damp_state[i] = (1.0f - damp) * v + damp * r->damp_state[i];
            out[i] = r->damp_state[i] * r->g[G_FB + i];
            sum += out[i];
        }
        for (i = 0; i < LINES; i++) {
            float fb = out[i] - (2.0f / LINES) * sum;
            delay_write(&r->line[i], late_in + fb);
            if (i & 1u) late_r += out[i]; else late_l += out[i];
        }

        out_l[(size_t)n * out_stride] += r->g[G_EARLY] * early_l + r->g[G_LATE] * late_l * 0.5f;
        out_r[(size_t)n * out_stride] += r->g[G_EARLY] * early_r + r->g[G_LATE] * late_r * 0.5f;
    }
    if (r->moving || !r->room_on)
        settle(r);
}
