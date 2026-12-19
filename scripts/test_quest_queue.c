/* Run on Linux from the project root:
 * cc -O2 -ffunction-sections -fdata-sections -Ixboxrecomp/src/platform \
 *   -Ixboxrecomp/src/config -Ixboxrecomp/include scripts/test_quest_queue.c \
 *   -Wl,--gc-sections -o /tmp/quest_queue && /tmp/quest_queue
 *
 * Drive the real command ring deterministically without a GPU. The fake
 * backend has a single HUD list. Flushing consumes it until frame reset.
 */
#define RHI_HAVE_VULKAN 1
#include "../xboxrecomp/src/d3d/rhi_thread.c"
#include <assert.h>

static int available = 1, active, entries, changes, draws;
DWORD GetTickCount(void) { return 1; }
DWORD GetCurrentThreadId(void) { return 1; }
BOOL SetEvent(HANDLE h) { (void)h; abort(); }
VOID SwitchToThread(void) { abort(); }

static int enter(int on)
{
    active = on && available;
    entries += active;
    return active;
}

static void flush(void)
{
    assert(!active);
    available = 0;
}

static void topology(uint32_t t) { assert(t == 3); changes++; }
static void layout(RhiVertexLayout *l) { assert(!l); changes++; }
static void raster(RhiRasterState *s) { assert(!s); changes++; }
static void depth(RhiDepthState *s, uint32_t ref) { assert(!s && ref <= 1); changes++; }
static void draw(uint32_t n, uint32_t first)
{
    assert(active && n == 3 && first == 0);
    draws++;
}

static void consume(void)
{
    while (T.tail != T.head) {
        Cmd *c = (Cmd *)(T.q + (T.tail & (Q_BYTES - 1)));
        run(c);
        T.tail += c->bytes;
    }
}

int main(void)
{
    static const RhiBackend fake = {
        .side = enter, .side_flush = flush, .set_topology = topology,
        .set_vertex_layout = layout, .set_depth_state = depth,
        .set_raster_state = raster, .draw = draw
    };
    T.real = &fake;
    T.q = malloc(Q_BYTES);
    assert(T.q);
    T.on = T.reuse_side = T.cache_binds = 1;
    T.head = T.tail = Q_BYTES - 16;
    for (int i = 0; i < 10000; ++i) {
        assert(t_side(1));
        t_set_topology(3);
        t_set_vertex_layout(NULL);
        t_set_raster_state(NULL);
        t_set_depth_state(NULL, i >= 5000);
        t_draw(3,0);
        t_side(0);
    }
    assert(T.side_reopens == 9999 && entries == 1);
    t_side_flush();
    consume();
    assert(entries == 10000 && draws == entries && changes == 5);
    assert(!t_side(1));
    available = 1;
    assert(t_side(1));
    t_side(0);
    consume();
    rhi_thread_sync();
    available = 0;
    assert(!t_side(1));
    t_set_topology(3);
    consume();
    assert(changes == 6);
    printf("HUD queue passed, %d draws, %lu queued reopens, %lu redundant binds skipped\n",
           draws, T.side_reopens, T.skipped_binds);
    free(T.q);
    return 0;
}
