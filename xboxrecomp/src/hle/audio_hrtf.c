/* Measured ears: see audio_hrtf.h. */
#include "audio_hrtf.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* One lock around the sets, which a sound's first play can make on any
 * thread. MSVC has no pthread.h, so Windows takes its own lock. */
#ifdef _WIN32
#include <windows.h>
static SRWLOCK g_lock = SRWLOCK_INIT;
#define HRTF_LOCK()   AcquireSRWLockExclusive(&g_lock)
#define HRTF_UNLOCK() ReleaseSRWLockExclusive(&g_lock)
#else
#include <pthread.h>
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
#define HRTF_LOCK()   pthread_mutex_lock(&g_lock)
#define HRTF_UNLOCK() pthread_mutex_unlock(&g_lock)
#endif

/* audio_hrtf_data.c (tools/hrtf/make_hrtf_table.py). */
extern const uint32_t recomp_hrtf_data_rate, recomp_hrtf_data_taps, recomp_hrtf_data_rings;
extern const float    recomp_hrtf_data_ring_el[];
extern const uint16_t recomp_hrtf_data_ring_count[];
extern const float    recomp_hrtf_data_scale;
extern const int16_t  recomp_hrtf_data[];
extern const char     recomp_hrtf_data_source[];

#define MAX_RINGS 32u
#define MAX_RATES 8u
#define SINC_HALF 16                 /* the resampler's reach, input taps each side */
#define HRTF_PI   3.14159265358979323846

struct RecompHrtf {
    uint32_t rate;
    float   *ir;                     /* per direction: left TAPS, right TAPS */
};

static uint32_t   g_rings, g_first[MAX_RINGS + 1];   /* where each ring starts, in directions */
static int        g_state;                           /* 0 not yet, 1 ready, -1 none */
static RecompHrtf g_sets[MAX_RATES];
static uint32_t   g_nsets;

int recomp_hrtf_present(void)
{
    return recomp_hrtf_data_rings >= 2u && recomp_hrtf_data_rings <= MAX_RINGS &&
           recomp_hrtf_data_taps == RECOMP_HRTF_TAPS;
}

const char *recomp_hrtf_source(void)
{
    return recomp_hrtf_data_source;
}

/* The measured set as floats, once. Called with g_lock held. */
static int load(void)
{
    uint32_t i, n;
    float *ir;

    if (g_state)
        return g_state > 0;
    g_state = -1;
    if (!recomp_hrtf_present())
        return 0;
    g_rings = recomp_hrtf_data_rings;
    for (i = 0, n = 0; i < g_rings; i++) {
        g_first[i] = n;
        n += recomp_hrtf_data_ring_count[i];
    }
    g_first[g_rings] = n;
    ir = (float *)malloc(sizeof(float) * n * 2u * RECOMP_HRTF_TAPS);
    if (!ir)
        return 0;
    for (i = 0; i < n * 2u * RECOMP_HRTF_TAPS; i++)
        ir[i] = (float)recomp_hrtf_data[i] * recomp_hrtf_data_scale;
    g_sets[0].rate = recomp_hrtf_data_rate;
    g_sets[0].ir = ir;
    g_nsets = 1;
    g_state = 1;
    fprintf(stderr, "[audio-hrtf] %u directions in %u rings: %s\n", n, g_rings,
            recomp_hrtf_data_source);
    return 1;
}

/* One response taken from the set's rate to `rate`: the band-limited curve
 * through its taps (a Hann-windowed sinc, cut at the lower of the two
 * Nyquists), sampled at the new rate and scaled so its gain at each
 * frequency is the same. */
static void resample(const float *in, float *out, double ratio /* in rate / out rate */)
{
    double cut = ratio > 1.0 ? 1.0 / ratio : 1.0;
    uint32_t m;
    int k;

    for (m = 0; m < RECOMP_HRTF_TAPS; m++) {
        double t = m * ratio, acc = 0.0;
        int c = (int)floor(t);
        for (k = c - SINC_HALF + 1; k <= c + SINC_HALF; k++) {
            double x, s, w;
            if (k < 0 || k >= (int)RECOMP_HRTF_TAPS)
                continue;
            x = (t - k) * cut;
            s = fabs(x) < 1e-9 ? 1.0 : sin(HRTF_PI * x) / (HRTF_PI * x);
            w = 0.5 + 0.5 * cos(HRTF_PI * (t - k) / (SINC_HALF + 1));
            acc += in[k] * s * w * cut;
        }
        out[m] = (float)(acc * ratio);
    }
}

const RecompHrtf *recomp_hrtf_at(uint32_t rate)
{
    const RecompHrtf *found = NULL;
    uint32_t i, n;

    if (!rate)
        return NULL;
    HRTF_LOCK();
    if (!load())
        goto out;
    if (fabs((double)rate - (double)g_sets[0].rate) <= 0.02 * (double)g_sets[0].rate) {
        found = &g_sets[0];
        goto out;
    }
    for (i = 1; i < g_nsets; i++)
        if (g_sets[i].rate == rate) {
            found = &g_sets[i];
            goto out;
        }
    if (g_nsets == MAX_RATES) {
        found = &g_sets[0];          /* rates enough: the nearest will do */
        goto out;
    }
    n = g_first[g_rings] * 2u;
    {
        float *ir = (float *)malloc(sizeof(float) * n * RECOMP_HRTF_TAPS);
        double ratio = (double)g_sets[0].rate / (double)rate;
        if (!ir) {
            found = &g_sets[0];
            goto out;
        }
        for (i = 0; i < n; i++)
            resample(g_sets[0].ir + (size_t)i * RECOMP_HRTF_TAPS,
                     ir + (size_t)i * RECOMP_HRTF_TAPS, ratio);
        g_sets[g_nsets].rate = rate;
        g_sets[g_nsets].ir = ir;
        found = &g_sets[g_nsets++];
        fprintf(stderr, "[audio-hrtf] the set resampled for %u Hz\n", rate);
    }
out:
    HRTF_UNLOCK();
    return found;
}

/* One ring's two measurements either side of `az` (degrees, clockwise from
 * ahead), added into each ear's filter at `w` of the whole. */
static void ring_add(const RecompHrtf *set, uint32_t ring, float az, float w,
                     float *left, float *right)
{
    uint32_t count = g_first[ring + 1] - g_first[ring], a0, a1, k;
    const float *p0, *p1;
    float step, t, w0, w1;

    if (w <= 0.0f)
        return;
    if (count == 1u) {
        a0 = a1 = 0u;
        t = 0.0f;
    } else {
        step = 360.0f / (float)count;
        t = az / step;
        a0 = (uint32_t)t;
        t -= (float)a0;
        a0 %= count;
        a1 = (a0 + 1u) % count;
    }
    w0 = w * (1.0f - t);
    w1 = w * t;
    p0 = set->ir + (size_t)(g_first[ring] + a0) * 2u * RECOMP_HRTF_TAPS;
    p1 = set->ir + (size_t)(g_first[ring] + a1) * 2u * RECOMP_HRTF_TAPS;
    for (k = 0; k < RECOMP_HRTF_TAPS; k++) {
        left[k] += w0 * p0[k] + w1 * p1[k];
        right[k] += w0 * p0[RECOMP_HRTF_TAPS + k] + w1 * p1[RECOMP_HRTF_TAPS + k];
    }
}

void recomp_hrtf_filters(const RecompHrtf *set, const float dir[3],
                         float left[RECOMP_HRTF_TAPS], float right[RECOMP_HRTF_TAPS])
{
    float y = dir[1], el, az, t;
    uint32_t r;

    memset(left, 0, sizeof(float) * RECOMP_HRTF_TAPS);
    memset(right, 0, sizeof(float) * RECOMP_HRTF_TAPS);
    if (!set || g_state <= 0) {
        left[0] = right[0] = 1.0f;
        return;
    }
    if (y > 1.0f) y = 1.0f;
    if (y < -1.0f) y = -1.0f;
    el = asinf(y) * 57.2957795f;
    az = atan2f(dir[0], dir[2]) * 57.2957795f;
    if (az < 0.0f) az += 360.0f;
    if (!(az >= 0.0f && az < 360.0f)) az = 0.0f;

    if (el <= recomp_hrtf_data_ring_el[0]) {
        ring_add(set, 0, az, 1.0f, left, right);
        return;
    }
    if (el >= recomp_hrtf_data_ring_el[g_rings - 1u]) {
        ring_add(set, g_rings - 1u, az, 1.0f, left, right);
        return;
    }
    for (r = 0; r + 1u < g_rings && el > recomp_hrtf_data_ring_el[r + 1u]; r++)
        ;
    t = (el - recomp_hrtf_data_ring_el[r]) /
        (recomp_hrtf_data_ring_el[r + 1u] - recomp_hrtf_data_ring_el[r]);
    ring_add(set, r, az, 1.0f - t, left, right);
    ring_add(set, r + 1u, az, t, left, right);
}
