/**
 * rhi_thread.c -- the renderer's backend run on a thread of its own.
 *
 * A title's thread makes every call the renderer makes: its own code, the
 * D3D8 translation, and under that the backend's bookkeeping and the
 * driver's (a headset's profile: of 12.6 ms a frame on one core, 2.2 ms is
 * the Vulkan backend and the driver under it, with five cores idle). This
 * is a backend that wraps another: the calls that only set state or draw
 * are written into a queue and return, and one worker thread makes them on
 * the real backend, in the order they were asked for. Everything
 * else -- a call that makes something, reads something back or returns an
 * answer the backend has to work out -- first waits for the queue to be
 * empty and is then made on the caller's own thread, while the worker has
 * nothing to do. So the real backend still sees one call at a time, in the
 * caller's order: what it draws is what it drew without this.
 *
 *   queued     set_*, draw, draw_indexed, clear_*, output_restore, the
 *              destroys, a uniform buffer's contents, a ring's unmap,
 *              image_set_render_extent, side(0), repeat side(1), side_flush
 *   answered   output_save and output_color_is (from what was last set
 *   here       through here), device_ready, view_image, image_get_desc,
 *              sample_count_supported (they read what never changes), a
 *              new blend, depth or raster state (a copy of its description)
 *              and a ring's map without overwrite (below)
 *   waited     every other create, map with discard, buffer_update of a buffer
 *   for        that is not a uniform one, image_update, image_copy, the
 *              readbacks, the occlusion calls, first side(1), present, and the
 *              swap chain's
 *
 * Buffers are the one handle wrapped (TBuf): a uniform buffer's map hands
 * out the wrapper's own copy and its unmap queues that copy, since the
 * backend's own shadow is read by the worker at each draw; a vertex or
 * index ring mapped without overwrite hands out the backend's own pointer
 * at once -- the bytes a draw reads are written before the draw is queued,
 * and nothing queued earlier reads that part of the ring.
 *
 * Only over the Vulkan backend (the wrapper answers output_save as that
 * backend does). RECOMP_RHI_THREAD=1, or `render_thread = 1` in the title's
 * settings; off unless asked. Callers of the backend's own entry points
 * (rhi_vulkan_*: a headset's frame, src/vr/vr_openxr.c) wait for the queue
 * first, through rhi_thread_sync, which those entry points call.
 *
 * One producer at a time, as the backends themselves expect of their
 * callers: a title that draws from two threads at once is no better served
 * here than there.
 */
#include "rhi_backend.h"

/* Said before the device is made by whoever knows better than the title's
 * settings (a headset's menu, src/vr): -1 nobody has. */
static int g_rhi_thread_want = -1;

void rhi_thread_want(int on)
{
    g_rhi_thread_want = on ? 1 : 0;
}

#if defined(RHI_HAVE_VULKAN)

#ifdef _WIN32
#include <windows.h>
#else
#include "win32_compat.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "recomp_config.h"

/* ---- atomics: one writer, one reader, each side reading the other's word ---- */

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#define A_LOAD(p)      ((uint64_t)_InterlockedCompareExchange64((volatile __int64 *)(p), 0, 0))
#define A_STORE(p, v)  ((void)_InterlockedExchange64((volatile __int64 *)(p), (__int64)(v)))
#define A_XCHG(p, v)   ((uint64_t)_InterlockedExchange64((volatile __int64 *)(p), (__int64)(v)))
#define CPU_PAUSE()    _mm_pause()
#else
#define A_LOAD(p)      __atomic_load_n((p), __ATOMIC_SEQ_CST)
#define A_STORE(p, v)  __atomic_store_n((p), (v), __ATOMIC_SEQ_CST)
#define A_XCHG(p, v)   __atomic_exchange_n((p), (v), __ATOMIC_SEQ_CST)
#if defined(__aarch64__)
#define CPU_PAUSE()    __asm__ __volatile__("yield")
#elif defined(__x86_64__) || defined(__i386__)
#define CPU_PAUSE()    __builtin_ia32_pause()
#else
#define CPU_PAUSE()    ((void)0)
#endif
#endif

/* ---- the queue ---- */

#define Q_BYTES   ((uint64_t)8u << 20)          /* a power of two */
#define Q_INLINE  (64u * 1024u)                 /* a payload over this is its own block */

typedef struct {
    uint32_t op;
    uint32_t bytes;                             /* header and payload, a multiple of 16 */
    uint64_t pad;
} Cmd;

enum {
    OP_PAD = 0,
    OP_SET_RENDER_TARGET, OP_SET_VIEWPORTS, OP_SET_SCISSOR, OP_SET_TOPOLOGY, OP_SET_VERTEX_LAYOUT,
    OP_SET_VERTEX_BUFFER, OP_SET_INDEX_BUFFER, OP_SET_SHADER, OP_SET_UNIFORM_BUFFERS,
    OP_SET_TEXTURES, OP_SET_SAMPLERS, OP_SET_BLEND_STATE, OP_SET_DEPTH_STATE, OP_SET_RASTER_STATE,
    OP_DRAW, OP_DRAW_INDEXED, OP_CLEAR_COLOR, OP_CLEAR_DEPTH,
    OP_BUFFER_UPDATE, OP_BUFFER_UPDATE_BLOCK, OP_BUFFER_UNMAP,
    OP_BUFFER_DESTROY, OP_IMAGE_DESTROY, OP_VIEW_DESTROY, OP_SHADER_DESTROY, OP_LAYOUT_DESTROY,
    OP_BLEND_DESTROY, OP_DEPTH_DESTROY, OP_RASTER_DESTROY, OP_SAMPLER_DESTROY,
    OP_IMAGE_SET_RENDER_EXTENT, OP_SIDE_OFF, OP_SIDE_FLUSH, OP_PASS_TAG,
    OP_SIDE_ON, OP_COUNT
};

/* A buffer as its callers hold it. */
typedef struct {
    RhiBuffer *real;
    uint32_t   size;
    int        uniform;
    int        mapped_once;                     /* its first map made on the backend */
    uint8_t   *stage;                           /* a uniform buffer's contents as its callers left them */
} TBuf;

static struct {
    const RhiBackend *real;
    int         on;
    uint8_t    *q;
    uint64_t    head;                           /* written by the producer */
    uint64_t    tail;                           /* written by the worker: all before it are made */
    uint64_t    sleeping;                       /* the worker is waiting on `wake` */
    uint64_t    quit;
    HANDLE      wake, thread;
    DWORD       worker_id;
    /* What was last set through here (output_save). */
    void       *color, *depth;
    uint32_t    nvp;
    RhiViewport vp[16];
    /* Producer-side bindings. The worker resolves buffer contents at draw
     * time, so updates still travel in order even when a bind is redundant. */
    RhiShader  *shader[2];
    RhiBuffer  *uniform[2][8];
    unsigned    shader_valid, uniform_valid[2];
    unsigned long skipped_binds;
    int         cache_binds, reuse_side, side_reserved;
    unsigned long side_reopens;
    RhiVertexLayout *layout;
    RhiRasterState *raster;
    RhiDepthState *depth_state;
    uint32_t    topology, stencil;
    int         layout_valid, raster_valid, depth_valid, topology_valid;
    /* The five-second line. */
    unsigned long n_cmds, n_draws, n_sync, n_wakes, n_full;
    unsigned long sync_by[16];
    /* How long the caller waited, each reason's and the worst single wait,
     * and the time it was kept by a full queue (microseconds). */
    uint64_t    sync_us[16], sync_worst_us, full_us;
#ifdef __ANDROID__
    int         worst_boundary;
    uint32_t    sampled_op;
    uint64_t    sampled_us;
#endif
    /* The worker's time with nothing to do, since it started (written by
     * the worker only; the line takes the difference). */
    uint64_t    idle_us;
    uint64_t    idle_said, said_us;
    DWORD       said;
} T;

/* A clock in microseconds for the waits: two reads a wait, none a call. */
static uint64_t now_us(void)
{
#ifdef _WIN32
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart)
        QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (uint64_t)(c.QuadPart / f.QuadPart) * 1000000u +
           (uint64_t)(c.QuadPart % f.QuadPart) * 1000000u / (uint64_t)f.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
#endif
}

enum { SY_CREATE, SY_MAP, SY_UPDATE, SY_READ, SY_OCCLUSION, SY_SIDE, SY_FRAME, SY_OTHER,
       SY_BUFFER, SY_IMAGE, SY_VIEW, SY_SHADER, SY_LAYOUT, SY_STATE, SY_SAMPLER, SY_COPY };

static DWORD WINAPI worker_main(LPVOID arg);
#ifndef _WIN32
void w32_thread_unpin(void);                /* src/platform/win32_compat.c */
#endif

static int on_worker(void)
{
    return T.on && GetCurrentThreadId() == T.worker_id;
}

int rhi_thread_on(void)
{
    return T.on;
}

/* 1 on the worker's thread: its waits are not a title thread's (rhi.c,
 * rhi_wait_begin). */
int rhi_thread_is_worker(void)
{
    return on_worker();
}

static void wake_worker(void)
{
    /* Only the call that finds it asleep wakes it, and says so. While the
     * worker was waking up, every command queued saw it still asleep and
     * set the event again, a lock and a futex call each: 700,000 in five
     * seconds of Ice Station with the device thread feeding it,
     * 200,000 from the title's own thread without. A wake that crosses the
     * worker's own timeout leaves the event set: one early return, no more. */
    if (A_LOAD(&T.sleeping) && A_XCHG(&T.sleeping, 0)) {
        T.n_wakes++;
        SetEvent(T.wake);
    }
}

/* Everything queued has been made, and the worker is between calls. */
static void drain(int why)
{
    uint64_t head, t0;
    unsigned spins = 0;
#ifdef __ANDROID__
    uint64_t sample = 0, sample_at = 0, longest = 0;
    uint32_t op = OP_COUNT;
#endif

    if (!T.on || on_worker())
        return;
    /* Synchronous calls may bypass this wrapper. Re-establish state
     * after every such boundary, even when the queue was already empty. */
    T.shader_valid = T.uniform_valid[0] = T.uniform_valid[1] = 0;
    T.layout_valid = T.raster_valid = T.depth_valid = T.topology_valid = 0;
    T.side_reserved = 0;
    head = T.head;
    if (A_LOAD(&T.tail) == head)
        return;
    T.n_sync++;
    T.sync_by[why]++;
    t0 = now_us();
    wake_worker();
    while (A_LOAD(&T.tail) != head) {
        if (++spins < 4000u) {
            CPU_PAUSE();
        } else {
#ifdef __ANDROID__
            /* Only sample a stalled queue, never timestamp individual
             * draws. This producer cannot reuse the slot during drain.
             * Count only time bracketed by two identical tail samples. */
            if (!(spins & 255u)) {
                uint64_t tail = A_LOAD(&T.tail), at = now_us();
                if (tail != head && sample_at && tail == sample && at - sample_at > longest) {
                    longest = at - sample_at;
                    op = ((const Cmd *)(T.q + (tail & (Q_BYTES - 1))))->op;
                }
                if (!sample_at || tail != sample) {
                    sample = tail;
                    sample_at = at;
                }
            }
#endif
            wake_worker();
            SwitchToThread();
        }
    }
    t0 = now_us() - t0;
    T.sync_us[why] += t0;
    if (t0 > T.sync_worst_us) {
        T.sync_worst_us = t0;
#ifdef __ANDROID__
        T.worst_boundary = why;
        T.sampled_op = op;
        T.sampled_us = longest;
#endif
    }
}

static void report(void);

void rhi_thread_sync(void)
{
    drain(SY_FRAME);
    if (T.on && !on_worker())
        report();
}

/* Until the worker has made room for `need` bytes after `head`. */
static void wait_room(uint64_t head, uint64_t need)
{
    uint64_t t0;

    if (head + need - A_LOAD(&T.tail) <= Q_BYTES)
        return;
    t0 = now_us();
    while (head + need - A_LOAD(&T.tail) > Q_BYTES) {
        T.n_full++;
        wake_worker();
        SwitchToThread();
    }
    T.full_us += now_us() - t0;
}

/* Room for a command of `bytes` (a multiple of 16), contiguous. */
static Cmd *q_begin(uint32_t op, uint32_t bytes)
{
    uint64_t head = T.head, at = head & (Q_BYTES - 1);
    Cmd *c;

    if (at + bytes > Q_BYTES) {
        /* Not to the end of the block: the rest is padding, and this one
         * starts at the top. */
        uint32_t rest = (uint32_t)(Q_BYTES - at);
        wait_room(head, rest);
        c = (Cmd *)(T.q + at);
        c->op = OP_PAD;
        c->bytes = rest;
        head += rest;
        A_STORE(&T.head, head);
        at = 0;
    }
    wait_room(head, bytes);
    c = (Cmd *)(T.q + at);
    c->op = op;
    c->bytes = bytes;
    return c;
}

static void q_end(const Cmd *c)
{
    A_STORE(&T.head, T.head + c->bytes);
    T.n_cmds++;
    wake_worker();
}

#define Q_SIZE(type)  ((uint32_t)((sizeof(Cmd) + sizeof(type) + 15u) & ~15u))
#define Q_PUT(opcode, type, name)                                           \
    Cmd *q_cmd_ = q_begin((opcode), Q_SIZE(type));                          \
    type *name = (type *)(q_cmd_ + 1)
#define Q_DONE()      q_end(q_cmd_)

/* ---- payloads ---- */

typedef struct { void *a, *b; } P2;
typedef struct { void *a; uint32_t x, y; } P1U2;
typedef struct { uint32_t x, y; int32_t z; uint32_t pad; } PU3;
typedef struct { uint32_t n, pad; RhiViewport v[16]; } PViewports;
typedef struct { uint32_t stage, slot, n, pad; void *p[]; } PSlots;

/* Most commands bind one or two slots. Reserve just the pointers used,
 * rounded up to the queue's alignment (48 bytes vs 160 on arm64). */
static Cmd *slots_begin(uint32_t op, uint32_t count)
{
    return q_begin(op, (uint32_t)((sizeof(Cmd) + sizeof(PSlots) + count * sizeof(void *) + 15u) & ~15u));
}
typedef struct { void *state; float factor[4]; uint32_t has_factor, mask; } PBlend;
typedef struct { void *view; float rgba[4]; } PClearColor;
typedef struct { void *view; uint32_t flags; float depth; uint32_t stencil, pad; } PClearDepth;
typedef struct { uint32_t slot, stride, offset, pad; void *buffer; } PVertexBuffer;
typedef struct { void *buffer; void *block; uint32_t size, pad; } PBufferUpdate;

/* ---- the worker ---- */

static void run(const Cmd *c)
{
    const RhiBackend *r = T.real;
    const void *p = c + 1;

    switch (c->op) {
    case OP_PAD:
        break;
    case OP_SET_RENDER_TARGET: {
        const P2 *a = p;
        r->set_render_target((RhiView *)a->a, (RhiView *)a->b);
        break;
    }
    case OP_SET_VIEWPORTS: {
        const PViewports *a = p;
        r->set_viewports(a->n, a->v);
        break;
    }
    case OP_SET_SCISSOR:
        r->set_scissor((const RhiRect *)p);
        break;
    case OP_SET_TOPOLOGY:
        r->set_topology(((const PU3 *)p)->x);
        break;
    case OP_SET_VERTEX_LAYOUT:
        r->set_vertex_layout((RhiVertexLayout *)((const P2 *)p)->a);
        break;
    case OP_SET_VERTEX_BUFFER: {
        const PVertexBuffer *a = p;
        r->set_vertex_buffer(a->slot, (RhiBuffer *)a->buffer, a->stride, a->offset);
        break;
    }
    case OP_SET_INDEX_BUFFER: {
        const P1U2 *a = p;
        r->set_index_buffer((RhiBuffer *)a->a, a->x, a->y);
        break;
    }
    case OP_SET_SHADER: {
        const P1U2 *a = p;
        r->set_shader(a->x, (RhiShader *)a->a);
        break;
    }
    case OP_SET_UNIFORM_BUFFERS: {
        const PSlots *a = p;
        r->set_uniform_buffers(a->stage, a->slot, a->n, (RhiBuffer *const *)a->p);
        break;
    }
    case OP_SET_TEXTURES: {
        const PSlots *a = p;
        r->set_textures(a->slot, a->n, (RhiView *const *)a->p);
        break;
    }
    case OP_SET_SAMPLERS: {
        const PSlots *a = p;
        r->set_samplers(a->slot, a->n, (RhiSampler *const *)a->p);
        break;
    }
    case OP_SET_BLEND_STATE: {
        const PBlend *a = p;
        r->set_blend_state((RhiBlendState *)a->state, a->has_factor ? a->factor : NULL, a->mask);
        break;
    }
    case OP_SET_DEPTH_STATE: {
        const P1U2 *a = p;
        r->set_depth_state((RhiDepthState *)a->a, a->x);
        break;
    }
    case OP_SET_RASTER_STATE:
        r->set_raster_state((RhiRasterState *)((const P2 *)p)->a);
        break;
    case OP_DRAW: {
        const PU3 *a = p;
        r->draw(a->x, a->y);
        break;
    }
    case OP_DRAW_INDEXED: {
        const PU3 *a = p;
        r->draw_indexed(a->x, a->y, a->z);
        break;
    }
    case OP_CLEAR_COLOR: {
        const PClearColor *a = p;
        r->clear_color((RhiView *)a->view, a->rgba);
        break;
    }
    case OP_CLEAR_DEPTH: {
        const PClearDepth *a = p;
        r->clear_depth((RhiView *)a->view, a->flags, a->depth, (uint8_t)a->stencil);
        break;
    }
    case OP_BUFFER_UPDATE: {
        const PBufferUpdate *a = p;
        r->buffer_update((RhiBuffer *)a->buffer, a + 1);
        break;
    }
    case OP_BUFFER_UPDATE_BLOCK: {
        const PBufferUpdate *a = p;
        r->buffer_update((RhiBuffer *)a->buffer, a->block);
        free(a->block);
        break;
    }
    case OP_BUFFER_UNMAP:
        r->buffer_unmap((RhiBuffer *)((const P2 *)p)->a);
        break;
    case OP_BUFFER_DESTROY:  r->buffer_destroy((RhiBuffer *)((const P2 *)p)->a); break;
    case OP_IMAGE_DESTROY:   r->image_destroy((RhiImage *)((const P2 *)p)->a); break;
    case OP_VIEW_DESTROY:    r->view_destroy((RhiView *)((const P2 *)p)->a); break;
    case OP_SHADER_DESTROY:  r->shader_destroy((RhiShader *)((const P2 *)p)->a); break;
    case OP_LAYOUT_DESTROY:  r->vertex_layout_destroy((RhiVertexLayout *)((const P2 *)p)->a); break;
    case OP_BLEND_DESTROY:   r->blend_state_destroy((RhiBlendState *)((const P2 *)p)->a); break;
    case OP_DEPTH_DESTROY:   r->depth_state_destroy((RhiDepthState *)((const P2 *)p)->a); break;
    case OP_RASTER_DESTROY:  r->raster_state_destroy((RhiRasterState *)((const P2 *)p)->a); break;
    case OP_SAMPLER_DESTROY: r->sampler_destroy((RhiSampler *)((const P2 *)p)->a); break;
    case OP_IMAGE_SET_RENDER_EXTENT: {
        const P1U2 *a = p;
        r->image_set_render_extent((RhiImage *)a->a, a->x, a->y);
        break;
    }
    case OP_SIDE_ON:
        (void)r->side(1);
        break;
    case OP_SIDE_OFF:
        (void)r->side(0);
        break;
    case OP_SIDE_FLUSH:
        r->side_flush();
        break;
    case OP_PASS_TAG:
        r->pass_tag((const char *)((const P2 *)p)->a);
        break;
    default:
        fprintf(stderr, "[RHI] render thread: a command it does not know (%u)\n", c->op);
        break;
    }
}

static DWORD WINAPI worker_main(LPVOID arg)
{
    uint64_t tail = 0;

    (void)arg;
    T.worker_id = GetCurrentThreadId();
#ifndef _WIN32
    w32_thread_unpin();                     /* not the one core a title's threads are kept to */
#endif
    for (;;) {
        uint64_t head = A_LOAD(&T.head);

        if (tail == head) {
            /* Nothing to do: look again for a while before sleeping. A
             * title's draws come a few tens of microseconds apart, and
             * each wake from sleep would cost its thread a system call. */
            unsigned spins;
            uint64_t t0 = now_us();
            for (spins = 0; spins < 20000u && A_LOAD(&T.head) == tail; spins++)
                CPU_PAUSE();
            if (A_LOAD(&T.head) == tail && !A_LOAD(&T.quit)) {
                A_STORE(&T.sleeping, 1);
                if (A_LOAD(&T.head) == tail && !A_LOAD(&T.quit))
                    WaitForSingleObject(T.wake, 20);
                A_STORE(&T.sleeping, 0);
            }
            A_STORE(&T.idle_us, A_LOAD(&T.idle_us) + (now_us() - t0));
            if (A_LOAD(&T.quit) && A_LOAD(&T.head) == tail)
                break;
            continue;
        }
        {
            const Cmd *c = (const Cmd *)(T.q + (tail & (Q_BYTES - 1)));
            uint32_t bytes = c->bytes;
            run(c);
            tail += bytes;
            A_STORE(&T.tail, tail);
        }
    }
    return 0;
}

/* ---- the report ---- */

static void report(void)
{
    static const char *const why[16] = { "a create", "a map", "an update", "a read back", "an occlusion test",
                                         "the side list", "the frame's end", "another", "a new buffer",
                                         "a new image", "a new view", "a new shader", "a new layout",
                                         "a new state", "a new sampler", "an image copy" };
    DWORD now = GetTickCount();
    uint64_t at = now_us(), idle = A_LOAD(&T.idle_us), span, busy, waited = 0;
    char line[1024];
    int k, n = 0;

    if (!T.said) {
        T.said = now;
        T.said_us = at;
        T.idle_said = idle;
        return;
    }
    if (now - T.said < 5000)
        return;
    line[0] = 0;
    for (k = 0; k < 16; k++) {
        waited += T.sync_us[k];
        if (T.sync_by[k] && n < (int)sizeof line - 64)
            n += snprintf(line + n, sizeof line - (size_t)n, "%s%lu for %s %.1f ms", n ? ", " : "",
                          T.sync_by[k], why[k], (double)T.sync_us[k] / 1000.0);
    }
    /* What the worker did: the window less its time with nothing to do. */
    span = at - T.said_us;
    busy = idle - T.idle_said < span ? span - (idle - T.idle_said) : 0;
    fprintf(stderr, "[RHI] render thread: %lu calls queued (%lu draws) in %.1f s; the caller waited "
            "for it %lu times, %.1f ms in all, the worst %.2f ms (%s); a full queue held it %.1f ms; "
            "the worker was busy %.1f ms; woke it %lu times, found the queue full %lu\n",
            T.n_cmds, T.n_draws, (double)span / 1e6, T.n_sync, (double)waited / 1000.0,
            (double)T.sync_worst_us / 1000.0, n ? line : "none", (double)T.full_us / 1000.0,
            (double)busy / 1000.0, T.n_wakes, T.n_full);
#ifdef __ANDROID__
    if (T.sync_worst_us >= 4000) {
        const char *type = T.sampled_op == OP_DRAW || T.sampled_op == OP_DRAW_INDEXED ? "draw" :
                           T.sampled_op == OP_COUNT ? "unsampled" : "command";
        fprintf(stderr, "[RHI] worst render wait at %s: %.2f ms, longest observed at %s %u: %.2f ms\n",
                why[T.worst_boundary], (double)T.sync_worst_us / 1000.0,
                type, T.sampled_op, (double)T.sampled_us / 1000.0);
    }
#endif
    if (T.cache_binds)
        fprintf(stderr, "[RHI] render thread: %lu redundant binds skipped, %lu HUD reopens queued\n",
                T.skipped_binds, T.side_reopens);
    T.side_reopens = 0;
    T.skipped_binds = 0;
    T.n_cmds = T.n_draws = T.n_sync = T.n_wakes = T.n_full = 0;
    memset(T.sync_by, 0, sizeof T.sync_by);
    memset(T.sync_us, 0, sizeof T.sync_us);
    T.sync_worst_us = T.full_us = 0;
    T.said = now;
    T.said_us = at;
    T.idle_said = idle;
}

/* ---- the backend's table: made on the caller's thread, the queue empty ---- */

#define SYNC(why)  drain(why)

static int t_device_create(const RhiDeviceDesc *d)
{
    (void)d;
    return -1;                              /* never the first backend: see rhi_thread_begin */
}

static void t_device_destroy(void)
{
    const RhiBackend *real = T.real;

    SYNC(SY_OTHER);
    A_STORE(&T.quit, 1);
    SetEvent(T.wake);
    WaitForSingleObject(T.thread, INFINITE);
    CloseHandle(T.thread);
    CloseHandle(T.wake);
    free(T.q);
    memset(&T, 0, sizeof T);
    g_rhi = real;
    real->device_destroy();
}

static int t_device_ready(void)                         { return T.real->device_ready(); }
static RhiView *t_swapchain_view(void)                  { SYNC(SY_FRAME); return T.real->swapchain_view(); }
static int t_swapchain_resize(uint32_t w, uint32_t h)   { SYNC(SY_FRAME); return T.real->swapchain_resize(w, h); }

static int32_t t_present(uint32_t interval)
{
    SYNC(SY_FRAME);
    report();
    return T.real->present(interval);
}

static int t_swapchain_readback(void *dst, uint32_t pitch, uint32_t *w, uint32_t *h)
{
    SYNC(SY_READ);
    return T.real->swapchain_readback(dst, pitch, w, h);
}

static void t_swapchain_set_vrr(int on)                 { SYNC(SY_OTHER); T.real->swapchain_set_vrr(on); }

/* ---- buffers ---- */

static RhiBuffer *t_buffer_create(const RhiBufferDesc *d, const void *initial)
{
    TBuf *b = (TBuf *)calloc(1, sizeof *b);

    if (!b)
        return NULL;
    SYNC(SY_BUFFER);
    b->real = T.real->buffer_create(d, initial);
    if (!b->real) {
        free(b);
        return NULL;
    }
    b->size = d->size;
    b->uniform = (d->bind & RHI_BIND_UNIFORM) != 0;
    if (b->uniform) {
        b->stage = (uint8_t *)calloc(1, d->size ? d->size : 1);
        if (!b->stage) {
            T.real->buffer_destroy(b->real);
            free(b);
            return NULL;
        }
        if (initial)
            memcpy(b->stage, initial, d->size);
    }
    return (RhiBuffer *)b;
}

static void q_ptr(uint32_t op, void *ptr)
{
    Q_PUT(op, P2, a);
    a->a = ptr;
    a->b = NULL;
    Q_DONE();
}

static void t_buffer_destroy(RhiBuffer *h)
{
    TBuf *b = (TBuf *)h;

    T.uniform_valid[0] = T.uniform_valid[1] = 0;
    q_ptr(OP_BUFFER_DESTROY, b->real);
    free(b->stage);
    free(b);
}

/* A uniform buffer's contents, as they are now, to the backend's. */
static void q_buffer_contents(TBuf *b, const void *data)
{
    if (b->size <= Q_INLINE) {
        uint32_t bytes = (uint32_t)((sizeof(Cmd) + sizeof(PBufferUpdate) + b->size + 15u) & ~15u);
        Cmd *c = q_begin(OP_BUFFER_UPDATE, bytes);
        PBufferUpdate *a = (PBufferUpdate *)(c + 1);
        a->buffer = b->real;
        a->block = NULL;
        a->size = b->size;
        memcpy(a + 1, data, b->size);
        q_end(c);
    } else {
        void *block = malloc(b->size);
        if (!block) {
            SYNC(SY_UPDATE);
            T.real->buffer_update(b->real, data);
            return;
        }
        memcpy(block, data, b->size);
        {
            Q_PUT(OP_BUFFER_UPDATE_BLOCK, PBufferUpdate, a);
            a->buffer = b->real;
            a->block = block;
            a->size = b->size;
            Q_DONE();
        }
    }
}

static void *t_buffer_map(RhiBuffer *h, uint32_t mode)
{
    TBuf *b = (TBuf *)h;

    if (b->uniform)
        return b->stage;
    if (mode == RHI_MAP_WRITE_NO_OVERWRITE && b->mapped_once)
        return T.real->buffer_map(b->real, mode);   /* the ring's own pointer: nothing changes */
    SYNC(SY_MAP);
    b->mapped_once = 1;
    return T.real->buffer_map(b->real, mode);
}

static void t_buffer_unmap(RhiBuffer *h)
{
    TBuf *b = (TBuf *)h;

    if (b->uniform)
        q_buffer_contents(b, b->stage);
    else
        q_ptr(OP_BUFFER_UNMAP, b->real);
}

static void t_buffer_update(RhiBuffer *h, const void *data)
{
    TBuf *b = (TBuf *)h;

    if (b->uniform) {
        memcpy(b->stage, data, b->size);
        q_buffer_contents(b, data);
        return;
    }
    SYNC(SY_UPDATE);                        /* a new version of the buffer: nothing queued may be before it */
    b->mapped_once = 1;
    T.real->buffer_update(b->real, data);
}

/* ---- images, views, shaders, states ---- */

static RhiImage *t_image_create(const RhiImageDesc *d, const RhiSubresourceData *init)
{
    SYNC(SY_IMAGE);
    return T.real->image_create(d, init);
}

static RhiImage *t_image_retain(RhiImage *img)          { SYNC(SY_OTHER); return T.real->image_retain(img); }
static void t_image_destroy(RhiImage *img)              { q_ptr(OP_IMAGE_DESTROY, img); }
static void t_image_get_desc(const RhiImage *img, RhiImageDesc *out) { T.real->image_get_desc(img, out); }

static void t_image_update(RhiImage *img, uint32_t sub, const RhiBox *box, const void *data,
                           uint32_t row_pitch, uint32_t slice_pitch)
{
    SYNC(SY_UPDATE);
    T.real->image_update(img, sub, box, data, row_pitch, slice_pitch);
}

static int t_image_readback(RhiImage *img, uint32_t sub, void *dst, uint32_t dst_pitch)
{
    SYNC(SY_READ);
    return T.real->image_readback(img, sub, dst, dst_pitch);
}

static RhiView *t_view_create(RhiImage *img, uint32_t kind, const RhiViewDesc *d)
{
    SYNC(SY_VIEW);
    return T.real->view_create(img, kind, d);
}

static void t_view_destroy(RhiView *v)                  { q_ptr(OP_VIEW_DESTROY, v); }
static RhiImage *t_view_image(const RhiView *v)         { return T.real->view_image(v); }
static int t_sample_count_supported(RhiFormat f, uint32_t n) { return T.real->sample_count_supported(f, n); }

static RhiShader *t_shader_create(uint32_t stage, const RhiShaderSource *src, char *err, size_t n)
{
    SYNC(SY_SHADER);
    return T.real->shader_create(stage, src, err, n);
}

static void t_shader_destroy(RhiShader *s)
{
    T.shader_valid = 0;
    q_ptr(OP_SHADER_DESTROY, s);
}

static RhiVertexLayout *t_vertex_layout_create(const RhiVertexElement *e, uint32_t n, const RhiShader *vs)
{
    SYNC(SY_LAYOUT);
    return T.real->vertex_layout_create(e, n, vs);
}

static void t_vertex_layout_destroy(RhiVertexLayout *l) { T.layout_valid = 0; q_ptr(OP_LAYOUT_DESTROY, l); }

/* A blend, depth or raster state is, to the Vulkan backend, a copy of its
 * description and nothing else (rhi_vulkan.c, v_blend_state_create): made
 * here and now, with nothing waited for. The renderer makes one whenever
 * the title's states change -- twenty a frame in a level. Their destroys
 * are queued, as every destroy is. */
static RhiBlendState *t_blend_state_create(const RhiBlendDesc *d)
{
    return T.real->blend_state_create(d);
}

static RhiDepthState *t_depth_state_create(const RhiDepthDesc *d)
{
    return T.real->depth_state_create(d);
}

static RhiRasterState *t_raster_state_create(const RhiRasterDesc *d)
{
    return T.real->raster_state_create(d);
}

static RhiSampler *t_sampler_create(const RhiSamplerDesc *d)
{
    SYNC(SY_SAMPLER);
    return T.real->sampler_create(d);
}

static void t_blend_state_destroy(RhiBlendState *s)     { q_ptr(OP_BLEND_DESTROY, s); }
static void t_depth_state_destroy(RhiDepthState *s)     { T.depth_valid = 0; q_ptr(OP_DEPTH_DESTROY, s); }
static void t_raster_state_destroy(RhiRasterState *s)   { T.raster_valid = 0; q_ptr(OP_RASTER_DESTROY, s); }
static void t_sampler_destroy(RhiSampler *s)            { q_ptr(OP_SAMPLER_DESTROY, s); }

/* ---- state and draws: queued ---- */

static void t_set_render_target(RhiView *color, RhiView *depth)
{
    Q_PUT(OP_SET_RENDER_TARGET, P2, a);
    a->a = color;
    a->b = depth;
    Q_DONE();
    T.color = color;
    T.depth = depth;
}

static void t_set_viewports(uint32_t n, const RhiViewport *vps)
{
    Q_PUT(OP_SET_VIEWPORTS, PViewports, a);
    if (n > 16)
        n = 16;
    a->n = n;
    memcpy(a->v, vps, n * sizeof vps[0]);
    Q_DONE();
    memcpy(T.vp, vps, n * sizeof vps[0]);
    T.nvp = n;
}

/* As the Vulkan backend's own (rhi_vulkan.c, v_output_save): the views and
 * the viewports last set. */
static void t_output_save(RhiOutputState *s)
{
    uint32_t i;

    s->color = T.color;
    s->depth = T.depth;
    s->viewport_count = T.nvp;
    for (i = 0; i < T.nvp && i < 16; i++)
        s->viewports[i] = T.vp[i];
}

static void t_output_restore(RhiOutputState *s)
{
    t_set_render_target((RhiView *)s->color, (RhiView *)s->depth);
    if (s->viewport_count)
        t_set_viewports(s->viewport_count, s->viewports);
    s->color = s->depth = NULL;
}

static int t_output_color_is(const RhiOutputState *s, const RhiView *v)
{
    return v && s->color == (const void *)v;
}

static void t_set_scissor(const RhiRect *r)
{
    Q_PUT(OP_SET_SCISSOR, RhiRect, a);
    *a = *r;
    Q_DONE();
}

static void t_set_topology(uint32_t t)
{
    if (T.cache_binds && T.topology_valid && T.topology == t) {
        T.skipped_binds++;
        return;
    }
    T.topology = t;
    T.topology_valid = 1;
    Q_PUT(OP_SET_TOPOLOGY, PU3, a);
    a->x = t;
    Q_DONE();
}

static void t_set_vertex_layout(RhiVertexLayout *l)
{
    if (T.cache_binds && T.layout_valid && T.layout == l) {
        T.skipped_binds++;
        return;
    }
    T.layout = l;
    T.layout_valid = 1;
    q_ptr(OP_SET_VERTEX_LAYOUT, l);
}

static void t_set_vertex_buffer(uint32_t slot, RhiBuffer *h, uint32_t stride, uint32_t offset)
{
    Q_PUT(OP_SET_VERTEX_BUFFER, PVertexBuffer, a);
    a->slot = slot;
    a->stride = stride;
    a->offset = offset;
    a->buffer = h ? ((TBuf *)h)->real : NULL;
    Q_DONE();
}

static void t_set_index_buffer(RhiBuffer *h, uint32_t bits, uint32_t offset)
{
    Q_PUT(OP_SET_INDEX_BUFFER, P1U2, a);
    a->a = h ? ((TBuf *)h)->real : NULL;
    a->x = bits;
    a->y = offset;
    Q_DONE();
}

static void t_set_shader(uint32_t stage, RhiShader *s)
{
    if (T.cache_binds) {
        unsigned idx = stage == RHI_STAGE_VERTEX ? 0 : 1;
        if ((T.shader_valid & (1u << idx)) && T.shader[idx] == s) {
            T.skipped_binds++;
            return;
        }
        T.shader_valid |= 1u << idx;
        T.shader[idx] = s;
    }
    Q_PUT(OP_SET_SHADER, P1U2, a);
    a->a = s;
    a->x = stage;
    a->y = 0;
    Q_DONE();
}

static void t_set_uniform_buffers(uint32_t stage, uint32_t slot, uint32_t n, RhiBuffer *const *b)
{
    uint32_t i;

    if (T.cache_binds && n) {
        unsigned idx = stage == RHI_STAGE_VERTEX ? 0 : 1;
        if (slot < 8 && n <= 8 - slot) {
            unsigned mask = ((1u << n) - 1u) << slot;
            int same = (T.uniform_valid[idx] & mask) == mask;
            for (i = 0; i < n; i++) {
                if (!same || T.uniform[idx][slot + i] != b[i]) {
                    same = 0;
                    T.uniform[idx][slot + i] = b[i];
                }
            }
            if (same) {
                T.skipped_binds++;
                return;
            }
            T.uniform_valid[idx] |= mask;
        } else {
            T.uniform_valid[idx] = 0;
        }
    }
    while (n) {                             /* sixteen at a time: more than any caller sets */
        uint32_t k = n > 16 ? 16 : n;
        Cmd *q_cmd_ = slots_begin(OP_SET_UNIFORM_BUFFERS, k);
        PSlots *a = (PSlots *)(q_cmd_ + 1);
        a->stage = stage;
        a->slot = slot;
        a->n = k;
        for (i = 0; i < k; i++)
            a->p[i] = b[i] ? ((TBuf *)b[i])->real : NULL;
        Q_DONE();
        b += k;
        slot += k;
        n -= k;
    }
}

static void q_slots(uint32_t op, uint32_t slot, uint32_t n, void *const *p)
{
    while (n) {
        uint32_t k = n > 16 ? 16 : n;
        Cmd *q_cmd_ = slots_begin(op, k);
        PSlots *a = (PSlots *)(q_cmd_ + 1);
        a->stage = 0;
        a->slot = slot;
        a->n = k;
        memcpy(a->p, p, k * sizeof p[0]);
        Q_DONE();
        p += k;
        slot += k;
        n -= k;
    }
}

static void t_set_textures(uint32_t slot, uint32_t n, RhiView *const *v)
{
    q_slots(OP_SET_TEXTURES, slot, n, (void *const *)v);
}

static void t_set_samplers(uint32_t slot, uint32_t n, RhiSampler *const *s)
{
    q_slots(OP_SET_SAMPLERS, slot, n, (void *const *)s);
}

static void t_set_blend_state(RhiBlendState *s, const float *factor, uint32_t mask)
{
    Q_PUT(OP_SET_BLEND_STATE, PBlend, a);
    a->state = s;
    a->has_factor = factor != NULL;
    if (factor)
        memcpy(a->factor, factor, sizeof a->factor);
    a->mask = mask;
    Q_DONE();
}

static void t_set_depth_state(RhiDepthState *s, uint32_t ref)
{
    if (T.cache_binds && T.depth_valid && T.depth_state == s && T.stencil == ref) {
        T.skipped_binds++;
        return;
    }
    T.depth_state = s;
    T.stencil = ref;
    T.depth_valid = 1;
    Q_PUT(OP_SET_DEPTH_STATE, P1U2, a);
    a->a = s;
    a->x = ref;
    a->y = 0;
    Q_DONE();
}

static void t_set_raster_state(RhiRasterState *s)
{
    if (T.cache_binds && T.raster_valid && T.raster == s) {
        T.skipped_binds++;
        return;
    }
    T.raster = s;
    T.raster_valid = 1;
    q_ptr(OP_SET_RASTER_STATE, s);
}

static void t_draw(uint32_t n, uint32_t first)
{
    Q_PUT(OP_DRAW, PU3, a);
    a->x = n;
    a->y = first;
    a->z = 0;
    Q_DONE();
    T.n_draws++;
}

static void t_draw_indexed(uint32_t n, uint32_t first, int32_t base)
{
    Q_PUT(OP_DRAW_INDEXED, PU3, a);
    a->x = n;
    a->y = first;
    a->z = base;
    Q_DONE();
    T.n_draws++;
}

static void t_clear_color(RhiView *v, const float *rgba)
{
    Q_PUT(OP_CLEAR_COLOR, PClearColor, a);
    a->view = v;
    memcpy(a->rgba, rgba, sizeof a->rgba);
    Q_DONE();
}

static void t_clear_depth(RhiView *v, uint32_t flags, float depth, uint8_t stencil)
{
    Q_PUT(OP_CLEAR_DEPTH, PClearDepth, a);
    a->view = v;
    a->flags = flags;
    a->depth = depth;
    a->stencil = stencil;
    Q_DONE();
}

/* ---- the rest: waited for ---- */

static int t_image_copy(RhiImage *dst, RhiImage *src)
{
    SYNC(SY_COPY);
    return T.real->image_copy(dst, src);
}

static int t_occlusion_begin(void)                      { SYNC(SY_OCCLUSION); return T.real->occlusion_begin(); }
static void t_occlusion_end(RhiOcclusion *out)          { SYNC(SY_OCCLUSION); T.real->occlusion_end(out); }

static int t_occlusion_result(const RhiOcclusion *t, uint64_t *samples)
{
    SYNC(SY_OCCLUSION);
    return T.real->occlusion_result(t, samples);
}

static int t_occlusion_ready(const RhiOcclusion *t)
{
    SYNC(SY_OCCLUSION);
    return T.real->occlusion_ready ? T.real->occlusion_ready(t) : 1;
}

static void t_image_set_render_extent(RhiImage *img, uint32_t w, uint32_t h)
{
    Q_PUT(OP_IMAGE_SET_RENDER_EXTENT, P1U2, a);
    a->a = img;
    a->x = w;
    a->y = h;
    Q_DONE();
}

static int t_side(int on)
{
    if (!on) {
        Q_PUT(OP_SIDE_OFF, PU3, a);
        a->x = 0;
        Q_DONE();
        return 0;
    }
    /* Only Vulkan is wrapped here. side(0) leaves its recording open.
     * The list is consumed only by side_flush or a submission, and all
     * paths that can submit drain this queue. Re-open the same list in
     * order without stopping the producer for every HUD element. */
    if (T.side_reserved) {
        q_end(q_begin(OP_SIDE_ON, sizeof(Cmd)));
        T.side_reopens++;
        return 1;
    }
    SYNC(SY_SIDE);
    int available = T.real->side(1);
    T.side_reserved = T.reuse_side && available;
    return available;
}

static void t_side_flush(void)
{
    T.side_reserved = 0;
    Q_PUT(OP_SIDE_FLUSH, PU3, a);
    a->x = 0;
    Q_DONE();
}

/* In order with the passes it names: a string that lives for the run. */
static void t_pass_tag(const char *tag)
{
    if (T.real->pass_tag)
        q_ptr(OP_PASS_TAG, (void *)tag);
}

static const RhiBackend rhi_thread_backend = {
    "vulkan",                               /* what draws: callers that ask the name mean that */
    t_device_create, t_device_destroy, t_device_ready, t_swapchain_view, t_swapchain_resize,
    t_present, t_swapchain_readback, t_swapchain_set_vrr,
    t_buffer_create, t_buffer_destroy, t_buffer_map, t_buffer_unmap, t_buffer_update,
    t_image_create, t_image_retain, t_image_destroy, t_image_get_desc, t_image_update, t_image_readback,
    t_view_create, t_view_destroy, t_view_image,
    t_sample_count_supported,
    t_shader_create, t_shader_destroy, t_vertex_layout_create, t_vertex_layout_destroy,
    t_blend_state_create, t_depth_state_create, t_raster_state_create, t_sampler_create,
    t_blend_state_destroy, t_depth_state_destroy, t_raster_state_destroy, t_sampler_destroy,
    t_set_render_target, t_output_save, t_output_restore, t_output_color_is, t_set_viewports, t_set_scissor,
    t_set_topology, t_set_vertex_layout, t_set_vertex_buffer, t_set_index_buffer, t_set_shader,
    t_set_uniform_buffers, t_set_textures, t_set_samplers, t_set_blend_state, t_set_depth_state,
    t_set_raster_state, t_draw, t_draw_indexed, t_clear_color, t_clear_depth,
    t_image_copy,
    t_occlusion_begin, t_occlusion_end, t_occlusion_result, t_occlusion_ready,
    t_image_set_render_extent,
    t_side, t_side_flush,
    t_pass_tag,
};

/* Called by rhi.c once the backend's device is made: the backend to use from
 * here on, which is `real` itself unless a render thread was asked for and
 * `real` is one it can stand in front of. */
const RhiBackend *rhi_thread_begin(const RhiBackend *real)
{
    RhiOutputState now;

    if (!(g_rhi_thread_want >= 0 ? g_rhi_thread_want
                                 : recomp_config_bool("RECOMP_RHI_THREAD", "render_thread", 0)))
        return real;
    if (real != &rhi_vulkan_backend) {
        fprintf(stderr, "[RHI] render thread: asked for, but only the Vulkan renderer has one "
                "(this is %s)\n", real->name);
        return real;
    }
    memset(&T, 0, sizeof T);
    T.q = (uint8_t *)malloc((size_t)Q_BYTES);
    T.wake = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!T.q || !T.wake) {
        fprintf(stderr, "[RHI] render thread: no memory for its queue; drawing on the caller's thread\n");
        free(T.q);
        memset(&T, 0, sizeof T);
        return real;
    }
    T.real = real;
#if defined(__ANDROID__)
    T.reuse_side = recomp_config_bool("RECOMP_RHI_REUSE_SIDE", "render_reuse_side", 1);
    T.cache_binds = recomp_config_bool("RECOMP_RHI_CACHE_BINDS", "render_cache_binds", 1);
#endif
    /* What is set now, before anything is set through here. */
    memset(&now, 0, sizeof now);
    real->output_save(&now);
    T.color = now.color;
    T.depth = now.depth;
    T.nvp = now.viewport_count > 16 ? 16 : now.viewport_count;
    memcpy(T.vp, now.viewports, T.nvp * sizeof T.vp[0]);
    T.thread = CreateThread(NULL, 0, worker_main, NULL, 0, &T.worker_id);
    if (!T.thread) {
        fprintf(stderr, "[RHI] render thread: could not be started; drawing on the caller's thread\n");
        CloseHandle(T.wake);
        free(T.q);
        memset(&T, 0, sizeof T);
        return real;
    }
    T.on = 1;
    fprintf(stderr, "[RHI] render thread: on (RECOMP_RHI_THREAD / render_thread): state and draws are "
            "queued for a thread of the renderer's own\n");
    return &rhi_thread_backend;
}

#else  /* !RHI_HAVE_VULKAN */

int  rhi_thread_is_worker(void) { return 0; }
int  rhi_thread_on(void) { return 0; }
void rhi_thread_sync(void) { }
const RhiBackend *rhi_thread_begin(const RhiBackend *real) { return real; }

#endif
