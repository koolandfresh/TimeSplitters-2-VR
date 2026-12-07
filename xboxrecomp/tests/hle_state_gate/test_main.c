/*
 * hle_state_gate -- the states that reach the host are the title's, at
 * every draw, with the polling's comparison on.
 *
 * src/hle/hle_d3d8_state.c reads the title's render state and texture stage
 * state arrays before each draw and sets on the host whatever moved. It
 * first compares each array whole with what it last read and leaves a loop
 * out where nothing did (g_seen_rs). This compiles that file
 * as it is, beside a host that only remembers what it was told and a block
 * of memory standing for the title's, and makes 300,000 draws with the
 * arrays changing between them as a title changes them: single states, the
 * pixel shader's constants, a shader selected or put away, a state changed
 * and changed back, a texture bound (the host rewrites a stage's operations
 * then, which is why those are sent at every draw). After every draw each
 * state the file forwards is read back from the host and has to be the
 * title's, converted as the file converts it:
 *
 *   on      the comparison on: what a title gets
 *   check   every loop run all the same, counted where one the comparison
 *           would have left out sends anything: none may
 *   off     no comparison, as before: the same rule holds, so the rule
 *           itself is the old behaviour's
 *
 * and with the comparison on, most draws' loops have to have been left out.
 *
 * `hle_state_gate_test time` says what a draw's polling costs each way on
 * this machine, over two million draws with nothing changed between them
 * and with one render state changed before each (by hand: not a test, and
 * a headset's cores are several times slower).
 *
 * No game and no renderer: one source file and a table of numbers.
 */
#include "hle_d3d8_state.c"

#include <stdlib.h>
#include <time.h>

/* ---- the title's side: memory, and where its arrays are ---- */

#define BASE_VA   0x00400000u
#define RS_VA     (BASE_VA + 0x1000u)
#define TS_VA     (BASE_VA + 0x2000u)
#define PS_VA(n)  (BASE_VA + 0x3000u + 0x200u * (uint32_t)(n))      /* shader objects */

static uint32_t g_mem[0x4000 / 4 + 0x400];

#if defined(XBOXRECOMP_SPLIT_TITLE)
#define TITLE_CONST
#else
#define TITLE_CONST const
TITLE_CONST uint32_t hle_var_D3D_g_RenderState = RS_VA;
TITLE_CONST uint32_t hle_var_D3D_g_DeferredRenderState = RS_VA + 4u * XRS_FOGENABLE;
TITLE_CONST uint32_t hle_var_D3D_g_ComplexRenderState = RS_VA + 4u * XRS_COMPLEX;
TITLE_CONST uint32_t hle_var_D3D_g_DeferredTextureState = TS_VA;
void (*TITLE_CONST hle_original_D3DDevice_SetRenderState_Simple)(void) = NULL;
#endif

/* ---- what the file asks of the rest of the runtime ---- */

void *recomp_lookup(ULONG address) { (void)address; return NULL; }
void *recomp_lookup_manual(ULONG address) { (void)address; return NULL; }
RECOMP_TLS int g_hle_original_depth;
uint32_t hle_d3d8_push_position(void) { return 0; }
int hle_d3d8_queue_simple_state(uint32_t lo, uint32_t hi, uint32_t method, uint32_t value)
{
    (void)lo; (void)hi; (void)method; (void)value;
    return 0;
}
DWORD hle_d3d8_report_tick(void) { return 1000; }       /* no report falls due */

/* ---- the host: what it was last told ---- */

static uint32_t h_rs[1024], h_ts[STAGES][256];
static uint8_t  h_rs_set[1024], h_ts_set[STAGES][256];
static uint32_t h_token;
static unsigned long h_rs_calls, h_ts_calls;

HRESULT host_SetRenderState(IDirect3DDevice8 *dev, D3DRENDERSTATETYPE state, DWORD value)
{
    (void)dev;
    if ((unsigned)state < 1024u) {
        h_rs[state] = value;
        h_rs_set[state] = 1;
    }
    h_rs_calls++;
    return 0;
}

HRESULT host_SetTextureStageState(IDirect3DDevice8 *dev, DWORD stage,
                                  D3DTEXTURESTAGESTATETYPE type, DWORD value)
{
    (void)dev;
    if (stage < STAGES && (unsigned)type < 256u) {
        h_ts[stage][type] = value;
        h_ts_set[stage][type] = 1;
    }
    h_ts_calls++;
    return 0;
}

void host_combiners_set_pixel_shader(DWORD token) { h_token = token; }

/* ---- the draws ---- */

static uint32_t g_seed = 0x9E3779B9u;
static uint32_t rnd(void)
{
    g_seed ^= g_seed << 13;
    g_seed ^= g_seed >> 17;
    g_seed ^= g_seed << 5;
    return g_seed;
}

/* Values of the kinds the states take, so that the converters meet ones
 * they know and a few they do not. */
static uint32_t a_value(void)
{
    static const uint32_t pool[] = {
        0, 1, 2, 3, 4, 5, 7, 8, 0x200, 0x201, 0x203, 0x204, 0x207, 0x300, 0x301, 0x302, 0x303,
        0x304, 0x305, 0x1E00, 0x1E01, 0x1D00, 0x1D01, 0x8006, 0x800A, 0x2600, 0x2601, 0x2901,
        0x812F, 0x3F800000, 0x41200000, 0xFF000000, 0x00FFFFFF, 0x80808080, 0x0F, 0x10101010,
    };
    return (rnd() & 7u) ? pool[rnd() % (sizeof pool / sizeof pool[0])] : rnd();
}

static unsigned long g_bad;

static void bad(const char *what, unsigned long draw, unsigned id, uint32_t have, uint32_t want)
{
    if (g_bad++ < 12)
        printf("  draw %lu: %s %u is 0x%08X on the host, the title's is 0x%08X\n", draw, what, id,
               have, want);
}

/* Every state the file forwards, read back from the host against the
 * title's now. */
static void check(unsigned long draw)
{
    size_t i, g;
    int s;

    for (i = 0; i < sizeof g_rs_map / sizeof g_rs_map[0]; i++) {
        uint32_t want = rs_to_host(g_rs_map[i].kind, guest_rs(g_rs_map[i].xbox));
        if (!h_rs_set[g_rs_map[i].host] || h_rs[g_rs_map[i].host] != want)
            bad("render state", draw, g_rs_map[i].host, h_rs[g_rs_map[i].host], want);
    }
    for (s = 0; s < STAGES; s++)
        for (i = 0; i < sizeof g_ts_map / sizeof g_ts_map[0]; i++) {
            uint32_t v = HLE_MEM32(TS_VA + (uint32_t)(s * STAGE_SIZE * 4) + 4 * ts_slot(g_ts_map[i].xbox));
            uint32_t want = ts_to_host(g_ts_map[i].kind, v);
            if (!h_ts_set[s][g_ts_map[i].host] || h_ts[s][g_ts_map[i].host] != want)
                bad("texture stage state", draw, (unsigned)(s * 1000 + g_ts_map[i].host),
                    h_ts[s][g_ts_map[i].host], want);
        }
    if (!g_ps_def_ok)
        return;
    if (!g_ps_def) {
        if (h_token != 0)
            bad("pixel shader token (none selected)", draw, 0, h_token, 0);
        return;
    }
    for (g = 0; g < sizeof g_ps_map / sizeof g_ps_map[0]; g++)
        for (i = 0; i < g_ps_map[g].count; i++) {
            unsigned host = (unsigned)g_ps_map[g].host + (unsigned)i;
            uint32_t want = ps_state((uint32_t)g_ps_map[g].xbox + (uint32_t)i);
            if (!h_rs_set[host] || h_rs[host] != want)
                bad("pixel shader state", draw, host, h_rs[host], want);
        }
    if (h_rs[D3DRS_PSTEXTUREMODES] != host_texture_modes(ps_state(54)))
        bad("pixel shader texture modes", draw, D3DRS_PSTEXTUREMODES, h_rs[D3DRS_PSTEXTUREMODES],
            host_texture_modes(ps_state(54)));
    if (h_token != (ps_state(53) & 0xFu))
        bad("pixel shader token", draw, 0, h_token, ps_state(53) & 0xFu);
}

/* A shader object with its definition in it (the CreatePixelShader form). */
static void make_shader(int n)
{
    uint32_t va = PS_VA(n), k;

    HLE_MEM32(va + PSDEF_SELF_PTR) = va + PSDEF_AT_HANDLE;
    for (k = 0; k < 0xE4u; k += 4)
        HLE_MEM32(va + PSDEF_AT_HANDLE + k) = a_value();
    HLE_MEM32(va + PSDEF_AT_HANDLE + 0xD4) = 1u + (rnd() % 8u);      /* combiner count */
}

static void change(void)
{
    uint32_t r = rnd() % 1000u, n, k;
    int s;

    if (r < 600)
        return;                                 /* the draw before's states */
    if (r < 760) {                              /* a render state or three (any slot) */
        for (n = 1 + rnd() % 3u; n; n--)
            HLE_MEM32(RS_VA + 4u * (rnd() % 166u)) = a_value();
    } else if (r < 800) {                       /* the pixel shader's constants */
        for (k = 10; k <= 25; k++)
            HLE_MEM32(RS_VA + 4u * k) = rnd();
    } else if (r < 880) {                       /* a texture stage state or two */
        for (n = 1 + rnd() % 2u; n; n--)
            HLE_MEM32(TS_VA + 4u * (rnd() % (STAGES * STAGE_SIZE))) = a_value();
    } else if (r < 930) {                       /* a pixel shader selected, or none */
        uint32_t which = rnd() % 5u;
        hle_d3d8_pixel_shader_selected(which < 4u ? PS_VA(which) : 0u);
    } else if (r < 950) {                       /* a state changed and changed back: nothing to send */
        uint32_t at = RS_VA + 4u * (rnd() % 166u), was = HLE_MEM32(at);
        HLE_MEM32(at) = was + 1u;
        HLE_MEM32(at) = was;
    } else if (r < 990) {                       /* a texture bound: the host rewrites the operations */
        for (s = 0; s < STAGES; s++) {
            h_ts[s][D3DTSS_COLOROP] = 0xDEAD0000u + (uint32_t)s;
            h_ts[s][D3DTSS_ALPHAOP] = 0xBEEF0000u + (uint32_t)s;
        }
    } else {                                    /* a shader's own definition rewritten, selected again */
        uint32_t which = rnd() % 4u;
        make_shader((int)which);
        hle_d3d8_pixel_shader_selected(PS_VA(which));
    }
}

int main(int argc, char **argv)
{
    static const char *const names[3] = { "off", "on", "check" };
    static const int order[3] = { 1, 2, 0 };
    IDirect3DDevice8 *dev = (IDirect3DDevice8 *)(uintptr_t)16;     /* never looked into */
    unsigned long draw = 0, left_out[3][3];
    uint32_t k;
    int p, n;

    g_xbox_mem_offset = (ptrdiff_t)((uintptr_t)g_mem - (uintptr_t)BASE_VA);
#if defined(XBOXRECOMP_SPLIT_TITLE)
    hle_var_D3D_g_RenderState = RS_VA;
    hle_var_D3D_g_DeferredRenderState = RS_VA + 4u * XRS_FOGENABLE;
    hle_var_D3D_g_ComplexRenderState = RS_VA + 4u * XRS_COMPLEX;
    hle_var_D3D_g_DeferredTextureState = TS_VA;
#endif
    for (k = 0; k < 166u; k++)
        HLE_MEM32(RS_VA + 4u * k) = a_value();
    for (k = 0; k < STAGES * STAGE_SIZE; k++)
        HLE_MEM32(TS_VA + 4u * k) = a_value();
    for (n = 0; n < 4; n++)
        make_shader(n);

    if (argc > 1 && strcmp(argv[1], "time") == 0) {
        int mode, moving;
        hle_d3d8_pixel_shader_selected(PS_VA(0));
        for (moving = 0; moving < 2; moving++)
            for (mode = 0; mode < 2; mode++) {
                clock_t t0;
                g_state_gate = mode;
                hle_d3d8_shadow_apply_states(dev);
                t0 = clock();
                for (n = 0; n < 2000000; n++) {
                    if (moving)
                        HLE_MEM32(RS_VA + 4u * 61u) = (uint32_t)n;      /* the alpha reference */
                    hle_d3d8_shadow_apply_states(dev);
                }
                printf("hle_state_gate: comparison %s, %s: %.0f ns a draw's polling\n",
                       mode ? "on " : "off", moving ? "one state changed a draw" : "nothing changed    ",
                       (double)(clock() - t0) / CLOCKS_PER_SEC * 1e9 / 2000000.0);
            }
        return 0;
    }

    for (p = 0; p < 3; p++) {
        unsigned long calls = h_rs_calls + h_ts_calls;

        g_state_gate = order[p];
        memset(&g_gate_n, 0, sizeof g_gate_n);
        for (n = 0; n < 100000; n++) {
            change();
            hle_d3d8_shadow_apply_states(dev);
            check(draw++);
        }
        left_out[p][0] = g_gate_n.rs;
        left_out[p][1] = g_gate_n.ps;
        left_out[p][2] = g_gate_n.ts;
        printf("hle_state_gate: comparison %-5s 100000 draws, %lu states set on the host; loops "
               "left out: render states %lu, the pixel shader's %lu, texture stage states %lu; "
               "wrong %lu\n", names[order[p]], h_rs_calls + h_ts_calls - calls, g_gate_n.rs,
               g_gate_n.ps, g_gate_n.ts, g_gate_n.wrong);
        if (g_gate_n.wrong) {
            printf("FAIL: a loop the comparison would have left out set a state\n");
            return 1;
        }
    }
    if (g_bad) {
        printf("FAIL: %lu states on the host were not the title's after a draw\n", g_bad);
        return 1;
    }
    if (left_out[0][0] < 40000ul || left_out[0][2] < 40000ul || left_out[0][1] < 20000ul) {
        printf("FAIL: with the comparison on, too few draws' loops were left out\n");
        return 1;
    }
    printf("OK\n");
    return 0;
}
