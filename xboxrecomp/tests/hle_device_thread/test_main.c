/*
 * hle_device_thread -- the device thread runs what the title queues, in
 * order, on its own thread, and never at the same time as the title's
 * thread makes a device call itself.
 *
 * src/hle/hle_d3d8_record.c, compiled as it is, with
 * RECOMP_D3D8_DEVICE_THREAD on (hle_d3d8_defer_on answers 2). A thread
 * standing for the title's queues a million calls (hle_d3d8_defer_op, as
 * the wrappers do, and xbox_D3D8DeviceRun's way in), and between them, at
 * random:
 *
 *   waits     hle_d3d8_device_sync: everything queued before it has run
 *             when it returns, and the worker is idle
 *   stretches hle_d3d8_device_begin/_end, in which the title's thread makes
 *             device calls itself: they run there, at once, in order with
 *             the queued ones, the worker idle throughout; xbox_D3D8DeviceRun
 *             runs at once inside one
 *   pauses    long enough for the worker to go to sleep, so it is woken
 *   frames    hle_d3d8_defer_flush, as the Swap calls it
 *   programs  host_vsh_create_shader (waits, made on the title's thread) and
 *             host_vsh_delete_shader (queued), on a few slots
 *   declarations host_vsh_set_declaration, queued and answered on the
 *             title's thread: its answer must be the one the worker finds
 *             (a live program accepted, a deleted or never made one
 *             refused), its inputs copied, and it must not wait
 *   draws     host_DrawPrimitiveUP and host_DrawIndexedPrimitiveUP, with
 *             vertices and indices of up to 6 KB that the fake device checks
 *             byte for byte: each hands the title's side of the queue to the
 *             worker, sometimes while it still runs the last (copied on
 *             behind it), and a sleeping worker is woken by one
 *   long runs of calls with no draw or wait, which go to the worker every
 *             64 KB
 *
 * Every call checks, when it runs, that it is the next one (a sequence
 * number), on the right thread, with nothing else running device calls
 * (a count of calls running at once). The wake path, the sleep path and the
 * waits are all reached (counted, and required).
 *
 * No game, no renderer: the file's other calls are stubs that are never
 * reached (stubs.c).
 */
#include "hle_d3d8_record.c"

#include <stdlib.h>

#define CALLS 1000000u

static volatile LONG g_running;          /* device calls running now: at most 1 */
static volatile LONG g_next = 1;         /* the sequence number to run next */
static volatile LONG g_bad;
static unsigned long g_on_worker, g_on_title, g_waits, g_stretches, g_pauses, g_frames;
static unsigned long g_sleeps_seen;
static DWORD g_title_id;

static void fail(const char *what, long seq)
{
    if (InterlockedIncrement(&g_bad) <= 10)
        fprintf(stderr, "FAIL: %s (call %ld)\n", what, seq);
}

typedef struct { long seq; int on_title; } TestCall;

static void device_call(const void *arg)
{
    const TestCall *c = (const TestCall *)arg;
    DWORD me = GetCurrentThreadId();

    if (InterlockedIncrement(&g_running) != 1)
        fail("two device calls at once", c->seq);
    if (c->seq != g_next)
        fail("out of order", c->seq);
    if (c->on_title ? me != g_title_id : me != g_dt_id)
        fail(c->on_title ? "a call of a stretch ran off the title's thread"
                         : "a queued call ran off the device thread", c->seq);
    if (!c->on_title && hle_d3d8_defer_recording())
        fail("the device thread would queue its own calls", c->seq);
    if (c->on_title)
        g_on_title++;
    else
        g_on_worker++;
    /* a little work, so the title gets ahead and the queue fills */
    {
        volatile unsigned k, x = 0;
        for (k = 0; k < (unsigned)(c->seq & 63); k++)
            x += k;
    }
    InterlockedExchange(&g_next, c->seq + 1);
    InterlockedDecrement(&g_running);
}

/* xbox_D3D8SetDeviceThread, as d3d8_device.c keeps it. */
static void (*g_sync_fn)(const char *);
static int  (*g_queue_fn)(void (*fn)(const void *), const void *, size_t);

void xbox_D3D8SetDeviceThread(void (*sync)(const char *why),
                              int (*queue)(void (*fn)(const void *arg), const void *arg,
                                           size_t size))
{
    g_sync_fn = sync;
    g_queue_fn = queue;
}

static void device_run(void (*fn)(const void *), const void *arg, size_t size)
{
    if (!g_queue_fn || !g_queue_fn(fn, arg, size))
        fn(arg);
}

/* As a host_ wrapper does it: queued while this thread records, else made. */
static void wrapper_call(const TestCall *c)
{
    if (hle_d3d8_defer_recording())
        hle_d3d8_defer_op(device_call, c, sizeof *c);
    else
        device_call(c);
}

/* A draw's bytes: the first word its sequence number, the second whether it
 * is made in a stretch, the rest a pattern of the two. The fake device
 * checks them all, so a payload put in the wrong place or cut short fails. */
static unsigned long g_draws, g_draws_direct, g_draw_bytes, g_size_hands, g_woken_by_draw;

static uint8_t pattern(long seq, size_t k)
{
    return (uint8_t)(seq * 31 + (long)k * 7 + (long)(k >> 8));
}

static void fill(uint8_t *p, size_t n, long seq, int on_title)
{
    int32_t s = (int32_t)seq, t = on_title;
    size_t k;

    for (k = 8; k < n; k++)
        p[k] = pattern(seq, k);
    memcpy(p, &s, 4);
    memcpy(p + 4, &t, 4);
}

static void drawn(const void *vertices, UINT vbytes, const void *indices, UINT ibytes)
{
    const uint8_t *v = (const uint8_t *)vertices;
    int32_t s, t;
    TestCall c;
    size_t k;

    memcpy(&s, v, 4);
    memcpy(&t, v + 4, 4);
    c.seq = s;
    c.on_title = t;
    for (k = 8; k < vbytes; k++)
        if (v[k] != pattern(c.seq, k)) {
            fail("a draw's vertices were not copied whole", c.seq);
            break;
        }
    if (indices)
        for (k = 0; k < ibytes; k++)
            if (((const uint8_t *)indices)[k] != (uint8_t)(c.seq * 13 + (long)k)) {
                fail("a draw's indices were not copied whole", c.seq);
                break;
            }
    device_call(&c);
}

/* prims of these "primitives" read one vertex, and one index, each. */
UINT d3d8_up_vertices_read(D3DPRIMITIVETYPE type, UINT prims) { (void)type; return prims; }
UINT d3d8_up_indices_read(D3DPRIMITIVETYPE type, UINT prims) { (void)type; return prims; }

static HRESULT __stdcall fake_draw_up(IDirect3DDevice8 *self, D3DPRIMITIVETYPE type, UINT prims,
                                      const void *vertices, UINT stride)
{
    (void)self;
    (void)type;
    drawn(vertices, prims * stride, NULL, 0);
    return S_OK;
}

static HRESULT __stdcall fake_draw_indexed_up(IDirect3DDevice8 *self, D3DPRIMITIVETYPE type,
                                              UINT min_index, UINT num_vertices, UINT prims,
                                              const void *indices, D3DFORMAT format,
                                              const void *vertices, UINT stride)
{
    (void)self;
    (void)type;
    (void)format;
    drawn(vertices, (min_index + num_vertices) * stride, indices, prims * 2u);
    return S_OK;
}

static IDirect3DDevice8Vtbl g_fake_vtbl;
static IDirect3DDevice8     g_fake_device = { &g_fake_vtbl };

IDirect3DDevice8 *hle_d3d8_shadow_device(void)
{
    return &g_fake_device;
}

/* A draw of n vertex bytes (and, indexed, n / 4 indices), as the title
 * makes one: queued while this thread records, else drawn at once. */
static void draw(long *seq, size_t n, int indexed, int on_title)
{
    static uint8_t v[6144], ix[6144];
    UINT stride = 8, verts = (UINT)((n + 7) / 8);
    HRESULT hr;
    size_t k;

    n = (size_t)verts * stride;
    fill(v, n, *seq, on_title);
    if (indexed) {
        UINT prims = verts / 4 ? verts / 4 : 1;

        for (k = 0; k < (size_t)prims * 2u; k++)
            ix[k] = (uint8_t)(*seq * 13 + (long)k);
        hr = host_DrawIndexedPrimitiveUP(&g_fake_device, D3DPT_TRIANGLELIST, 0, verts, prims, ix,
                                         D3DFMT_INDEX16, v, stride);
    } else {
        hr = host_DrawPrimitiveUP(&g_fake_device, D3DPT_TRIANGLELIST, verts, v, stride);
    }
    if (FAILED(hr))
        fail("a draw refused", *seq);
    (*seq)++;
    if (on_title) {
        g_draws_direct++;
    } else {
        g_draws++;
        g_draw_bytes += (unsigned long)n;
        if (g_st_len)
            fail("a draw did not hand the queue to the worker", *seq - 1);
    }
}

/* The device layer's programs, as d3d8_vsh.c keeps them (these replace it):
 * a slot in use from its making to its delete. g_model_live is the test's own
 * account, as the title's thread has asked. */
#define TEST_SLOTS 8u
static int g_slot_in_use[TEST_SLOTS];
static int g_model_live[TEST_SLOTS];
static unsigned long g_creates, g_deletes, g_decls, g_decls_direct, g_decls_refused;

BOOL d3d8_vsh_is_programmable(DWORD handle)
{
    return handle >= 0x10000u;
}

HRESULT d3d8_vsh_create_shader(const DWORD *microcode, int num_insns, DWORD *out_handle)
{
    unsigned s;

    (void)microcode;
    (void)num_insns;
    if (GetCurrentThreadId() != g_title_id)
        fail("a program made off the title's thread", 0);
    if (g_running || g_dt_busy || g_dq_len || g_st_len)
        fail("a program made with the device thread busy", 0);
    for (s = 0; s < TEST_SLOTS; s++)
        if (!g_slot_in_use[s]) {
            g_slot_in_use[s] = 1;
            *out_handle = 0x10000u + s;
            return S_OK;
        }
    return E_OUTOFMEMORY;
}

HRESULT d3d8_vsh_delete_shader(DWORD handle)
{
    if (InterlockedIncrement(&g_running) != 1)
        fail("two device calls at once (a delete)", 0);
    if (handle - 0x10000u < TEST_SLOTS)
        g_slot_in_use[handle - 0x10000u] = 0;
    InterlockedDecrement(&g_running);
    return S_OK;
}

/* inputs[0].offset carries the call's sequence number and .format whether
 * it is made in a stretch; inputs[k].reg is k + 1. */
HRESULT d3d8_vsh_set_declaration(DWORD handle, const D3D8VshInput *inputs, int count)
{
    TestCall c;
    int k;

    if (count < 1 || !inputs) {
        fail("a declaration arrived without its inputs", 0);
        return E_INVALIDARG;
    }
    c.seq = (long)inputs[0].offset;
    c.on_title = (int)inputs[0].format;
    for (k = 0; k < count; k++)
        if (inputs[k].reg != k + 1)
            fail("a declaration's inputs were not copied whole", c.seq);
    if (handle - 0x10000u >= TEST_SLOTS || !g_slot_in_use[handle - 0x10000u])
        fail("a declaration answered S_OK found no program", c.seq);
    device_call(&c);
    return S_OK;
}

/* A declaration of slot s (TEST_SLOTS: a handle never made), checked against
 * the test's account. */
static void declaration(unsigned s, long *seq, int on_title)
{
    D3D8VshInput in[4];
    int n = 1 + (int)(*seq & 3), k, live = s < TEST_SLOTS && g_model_live[s];
    HRESULT hr;

    for (k = 0; k < n; k++) {
        in[k].reg = k + 1;
        in[k].format = (RhiFormat)0;
        in[k].offset = 0;
    }
    in[0].offset = (UINT)*seq;
    in[0].format = (RhiFormat)on_title;
    hr = host_vsh_set_declaration(0x10000u + s, in, n);
    if (live) {
        if (FAILED(hr))
            fail("a declaration of a live program refused", *seq);
        (*seq)++;
        if (on_title)
            g_decls_direct++;
        else
            g_decls++;
    } else {
        if (SUCCEEDED(hr))
            fail("a declaration of no program accepted", *seq);
        g_decls_refused++;
    }
}

static unsigned long rng = 12345u;
static unsigned rnd(unsigned n)
{
    rng = rng * 1103515245u + 12345u;
    return (unsigned)((rng >> 8) % n);
}

static void program_op(unsigned s)
{
    static const DWORD code[4] = {0, 0, 0, 0};
    DWORD h = 0;

    if (g_model_live[s]) {
        host_vsh_delete_shader(0x10000u + s);
        g_model_live[s] = 0;
        g_deletes++;
    } else if (SUCCEEDED(host_vsh_create_shader(code, 1, &h))) {
        if (h - 0x10000u >= TEST_SLOTS || g_model_live[h - 0x10000u])
            fail("a program made over a live one", 0);
        else
            g_model_live[h - 0x10000u] = 1;
        g_creates++;
    } else {
        fail("a program could not be made", 0);
    }
}

static unsigned live_slot(void)
{
    unsigned s, from = rnd(TEST_SLOTS);

    for (s = 0; s < TEST_SLOTS; s++)
        if (g_model_live[(from + s) % TEST_SLOTS])
            return (from + s) % TEST_SLOTS;
    return TEST_SLOTS;
}

static void all_run(long seq, const char *after)
{
    if (g_next != seq)
        fail(after, seq);
    if (g_running || g_dt_busy || g_dq_len || g_st_len)
        fail("the device thread not idle", seq);
}

/* A queued call that is no draw: the title's side never holds a hand-over's
 * worth after it. */
static void queued_call(long *seq, unsigned r)
{
    TestCall c;

    c.seq = (*seq)++;
    c.on_title = 0;
    if (r & 1)
        wrapper_call(&c);
    else
        device_run(device_call, &c, sizeof c);
    if (g_st_len >= DT_HAND_BYTES)
        fail("the title's side held 64 KB and kept it", c.seq);
}

/* Until the worker has run everything before seq, with no wait to make it,
 * a second at most. */
static int ran_unasked(long seq)
{
    int ms;

    for (ms = 0; ms < 1000 && g_next != seq; ms++)
        Sleep(1);
    return g_next == seq;
}

int main(void)
{
    long seq = 1;
    unsigned long i, wakes, hands, appends;

    g_fake_vtbl.DrawPrimitiveUP = fake_draw_up;
    g_fake_vtbl.DrawIndexedPrimitiveUP = fake_draw_indexed_up;

#ifdef _WIN32
    _putenv("RECOMP_D3D8_DEVICE_THREAD=1");
#else
    setenv("RECOMP_D3D8_DEVICE_THREAD", "1", 1);
#endif
    g_title_id = GetCurrentThreadId();
    if (hle_d3d8_defer_on() != 2 || !g_queue_fn || !g_sync_fn) {
        fprintf(stderr, "FAIL: the device thread did not start\n");
        return 1;
    }
    if (!hle_d3d8_defer_recording() || hle_d3d8_defer_hle()) {
        fprintf(stderr, "FAIL: the title's thread does not queue device calls, or queues HLE code\n");
        return 1;
    }
    for (i = 0; i < CALLS && !g_bad; i++) {         /* the first failure ends it */
        unsigned r = rnd(1000);
        TestCall c;

        if (r < 3) {                                     /* a wait */
            hle_d3d8_device_sync("a test wait");
            all_run(seq, "a wait returned before its calls ran");
            g_waits++;
        } else if (r < 5) {                              /* a stretch of the title's own */
            DWORD was = hle_d3d8_device_begin("a test stretch");
            int k, n = 1 + (int)rnd(4);

            all_run(seq, "a stretch began before the calls queued ran");
            if (hle_d3d8_defer_recording())
                fail("a stretch still queues", seq);
            for (k = 0; k < n; k++) {
                unsigned s;

                if (rnd(3) == 0 && (s = live_slot()) < TEST_SLOTS) {
                    declaration(s, &seq, 1);     /* made at once, in order */
                    continue;
                }
                if (rnd(3) == 0) {
                    draw(&seq, 8 + rnd(600), (int)rnd(2), 1);   /* drawn at once */
                    continue;
                }
                c.seq = seq++;
                c.on_title = 1;
                if (k & 1)
                    device_run(device_call, &c, sizeof c);
                else
                    wrapper_call(&c);
            }
            hle_d3d8_device_end(was);
            g_stretches++;
        } else if (r < 6 && rnd(4) == 0) {               /* long enough to sleep */
            Sleep(2);
            if (g_dt_sleeping) {
                g_sleeps_seen++;
                /* a draw, and nothing else, must wake it */
                draw(&seq, 64, (int)rnd(2), 0);
                if (ran_unasked(seq))
                    g_woken_by_draw++;
                else
                    fail("a draw handed to a sleeping worker never ran", seq - 1);
            }
            g_pauses++;
        } else if (r < 8) {                              /* a frame's end */
            hle_d3d8_defer_flush();
            all_run(seq, "a frame's end returned before its calls ran");
            g_frames++;
        } else if (r < 10) {                             /* a program made or deleted */
            program_op(rnd(TEST_SLOTS));
        } else if (r < 60) {                             /* a declaration, maybe of none */
            declaration(rnd(TEST_SLOTS + 1), &seq, 0);
        } else if (r < 160) {                            /* a draw, up to 6 KB */
            draw(&seq, 8 + rnd(6136), (int)rnd(2), 0);
        } else if (r == 999 && rnd(20) == 0) {           /* 70 KB of calls, no draw */
            unsigned long before = g_dt_hands;
            int k;

            for (k = 0; k < 2200; k++)
                queued_call(&seq, rnd(2));
            if (g_dt_hands == before)
                fail("70 KB of calls never went to the worker", seq);
            else
                g_size_hands++;
        } else {
            queued_call(&seq, r);
        }
    }
    hle_d3d8_device_sync("the end");
    all_run(seq, "the last wait returned before its calls ran");
    wakes = g_dt_wakes;
    hands = g_dt_hands;
    appends = g_dt_appends;
    {
        unsigned w;
        unsigned long vp = 0;

        for (w = 0; w < g_dt_nwait; w++)
            if (strcmp(g_dt_wait[w].why, "a vertex program") == 0)
                vp = g_dt_wait[w].n;
        if (vp != g_creates)                 /* making one waits; a declaration must not */
            fail("a declaration waited for the device thread", (long)vp);
    }
    hle_d3d8_device_thread_report(1.0);
    printf("%ld calls: %lu on the device thread, %lu in the title's stretches; %lu waits, "
           "%lu stretches, %lu frames, %lu pauses (asleep after %lu); woken %lu times\n",
           seq - 1, g_on_worker, g_on_title, g_waits, g_stretches, g_frames, g_pauses,
           g_sleeps_seen, wakes);
    printf("programs: %lu made, %lu deleted; declarations: %lu queued, %lu in stretches, "
           "%lu refused\n", g_creates, g_deletes, g_decls, g_decls_direct, g_decls_refused);
    printf("draws: %lu queued (%lu KB), %lu in stretches; handed over %lu times, %lu onto a queue "
           "not yet taken, %lu at 64 KB; a sleeping worker woken by a draw %lu times\n",
           g_draws, g_draw_bytes / 1024u, g_draws_direct, hands, appends, g_size_hands,
           g_woken_by_draw);
    if (!g_waits || !g_stretches || !g_frames || !g_sleeps_seen || !wakes || !g_creates ||
        !g_deletes || !g_decls || !g_decls_direct || !g_decls_refused || !g_draws ||
        !g_draws_direct || !appends || !g_size_hands || !g_woken_by_draw)
        fail("a path was never reached", 0);
    if (g_bad) {
        printf("FAIL: %ld\n", (long)g_bad);
        return 1;
    }
    printf("PASS\n");
    return 0;
}
