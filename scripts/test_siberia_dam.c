/* Built by test_siberia_dam.py with functions from this build's own lift. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#define RECOMP_GENERATED_CODE
#define RECOMP_NO_SIMD
#include "recomp_funcs.h"
#undef RECOMP_ITAIL
#define RECOMP_ITAIL(x) abort()
#undef RECOMP_BACKEDGE
#define RECOMP_BACKEDGE() ((void)0)

RECOMP_TLS struct recomp_cpu g_cpu;
ptrdiff_t g_xbox_mem_offset;
static unsigned char ram[0x800000];
#define TS2_MEM32(a) MEM32(a)
#define TS2_PTR8(a) ((char *)&ram[a])

static uint32_t next_va = 0x700000, rows, selected;
static const char *preview;
static int ts2_vr_ok(uint32_t a, uint32_t n) { return a && a < sizeof ram && n <= sizeof ram - a; }
static uint32_t xbox_HeapAlloc(uint32_t n, uint32_t align)
{
    uint32_t va = (next_va + align - 1) & ~(align - 1);
    assert(ts2_vr_ok(va, n));
    next_va = va + n;
    return va;
}
static uint32_t ts2_guest_string(const char *s)
{
    uint32_t va = xbox_HeapAlloc(strlen(s) + 1, 4);
    strcpy(TS2_PTR8(va), s);
    return va;
}
static FILE *xbox_guest_fopen(const char *s, const char *mode)
{
    assert(!strcmp(s, "\\Device\\CdRom0\\data\\arcade\\l_105.pak"));
    return preview ? fopen(preview, mode) : NULL;
}
static void mount_preview(void)
{
    uint32_t h[5], dir, names, rec = 0x3585F8 + 32 * MEM32(0x3585D8);
    FILE *f = fopen(preview, "rb");
    assert(!strcmp(TS2_PTR8(MEM32(g_esp + 4)), "host0:data/arcade/l_105.pak"));
    assert(f && fread(h, 4, 5, f) == 5 && h[2] < 20000);
    dir = xbox_HeapAlloc(h[2] * 12, 4);
    names = xbox_HeapAlloc(h[4], 4);
    assert(!fseek(f, h[1], SEEK_SET) && fread(&ram[dir], 12, h[2], f) == h[2]);
    assert(!fseek(f, h[3], SEEK_SET) && fread(&ram[names], 1, h[4], f) == h[4]);
    fclose(f);
    for (uint32_t i = 0; i < h[2]; i++)
        MEM32(dir + 12 * i) += names;
    MEM32(rec + 12) = h[2];
    MEM32(rec + 24) = dir;
    MEM32(0x3585D8)++;
    g_esp += 4;
}
static const struct { uint32_t level; void (*mount)(void); } k_ts2_rando = {0x4A46EC, mount_preview};

#include "../src/ts2_dam.h"
#include "lift.inc"

#define STUB(fn, value) void fn(void) { g_eax = (value); g_esp += 4; }
STUB(sub_000ED390, 0x520000)
STUB(sub_000F0580, 240)
STUB(sub_000F0EC0, 0x530000 + 256 * rows++)
STUB(sub_000ED7D0, selected)
STUB(sub_00088010, 0)
STUB(sub_001AE970, 0)
STUB(sub_001D29C7, 0)
STUB(sub_000F1160, 0)
STUB(sub_000F02C0, 0)
STUB(sub_000EDD50, 0)
STUB(sub_000ED750, 0)
STUB(sub_000EDEC0, 0)
STUB(sub_000EFA60, 0)
STUB(sub_000874C0, 0)

static uint32_t invoke(void (*fn)(void), uint32_t arg)
{
    g_esp = 0x600000;
    MEM32(g_esp + 4) = arg;
    fn();
    assert(g_esp == 0x600004);
    return g_eax;
}

static void check_list(uint32_t frontend, uint32_t rule, int network, int extra)
{
    unsigned char stock[20 * 256];
    uint32_t count, label = MEM32(0x335EA8) + DAM_NAME * 4, before = MEM32(label);
    MEM32(0x35C40C) = frontend;
    MEM32(0x35C42C) = rule;
    MEM32(0x39A798) = network;
    rows = 0;
    memset(&ram[0x530000], 0, sizeof stock);
    invoke(sub_00094360_gen, 0x510000);
    count = rows;
    assert(count && count < 20);
    memcpy(stock, &ram[0x530000], sizeof stock);
    rows = 0;
    memset(&ram[0x530000], 0, sizeof stock);
    invoke(sub_00094360, 0x510000);
    assert(rows == count + extra && !memcmp(stock, &ram[0x530000], count * 256));
    assert(MEM32(label) == before && !MEM32(DAM_ROW + 0x1C));
    if (!extra) {
        assert(invoke(sub_000DEA80, 35) == DAM_ARCADE);
        return;
    }
    selected = 0x530000 + count * 256;
    assert(MEM32(selected + 24) == 17 && !(MEM32(selected + 40) & 1));
    assert(!strcmp(TS2_PTR8(MEM32(selected + 32)), "Siberia Dam"));
    assert(MEM32(selected + 48) == 0x941F0);
    invoke(sub_000941F0, 0x510000);
    assert(MEM32(0x35C418) == 17 && MEM32(0x35C41C) == 35);
    MEM32(0x4AD80C) = 3;
    assert(invoke(sub_000DEAE0, 35) == ts2_dam_layout && ts2_dam_layout);
    MEM32(0x4AD80C) = 4;
    assert(invoke(sub_000DEAE0, 35) == 0x2F8E70);
}

/* Use a real profile slot with zero medal and challenge bits. Check a
 * stock starter and two reward requirements so an unlock-all override
 * cannot accidentally turn this into a passing first-run test. */
static void fresh_profile(uint32_t slot)
{
    uint32_t profile = 0x560000 + slot * 0x20D8;
    memset(&ram[profile], 0, 0x20D8);
    MEM32(0x493144) = 0x560000;
    MEM32(0x3F4E90) = slot;
    MEM32(0x3F4E8C) = profile;
    MEM32(0x35F228) = MEM32(0x35F22C) = 0;
    assert(invoke(sub_001AEA70, 0) == 1);
    assert(invoke(sub_001AEA70, 6) == 0);
    assert(invoke(sub_001AEA70, 13) == 0);
}

int main(int argc, char **argv)
{
    FILE *f = fopen("guest.bin", "rb");
    assert(argc == 2 && f && fread(ram, 1, sizeof ram, f) == sizeof ram);
    fclose(f);
    g_xbox_mem_offset = (ptrdiff_t)ram;
    MEM32(0x3864FC) = 0;
    MEM32(0x4A46EC) = 101;
    MEM32(0x3585D8) = 1;
    g_esp = 0x600000;
    fresh_profile(0);
    ts2_dam_preview();
    check_list(5, 3, 0, 1);
    check_list(5, 4, 0, 1);
    assert(MEM32(DAM_ROW + 8) == UINT32_MAX);
    fresh_profile(15);
    preview = argv[1];
    ts2_dam_preview();
    assert(MEM32(0x3585D8) == 2 && MEM32(0x3585F8 + 32 + 12) == 1);
    MEM32(DAM_TEXTURE_ENTRY + 8) = UINT32_MAX;
    check_list(5, 3, 0, 1);
    assert(MEM32(DAM_ROW + 8) == UINT32_MAX);
    MEM32(DAM_TEXTURE_ENTRY + 8) = 42;
    check_list(5, 4, 0, 1);
    assert(MEM32(DAM_ROW + 8) == DAM_TEXTURE);
    check_list(5, 5, 0, 0);
    check_list(6, 3, 0, 0);
    check_list(5, 3, 1, 0);
    check_list(11, 4, 0, 0);
    MEM32(0x4A46EC) = 35;
    ts2_dam_preview();
    assert(MEM32(DAM_ROW + 8) == UINT32_MAX && MEM32(DAM_TEXTURE_ENTRY) == 0xC000);
    assert(MEM32(0x2D109C) == DAM_ARCADE && MEM32(DAM_ARCADE + 0x28) == 5);
    uint32_t va = ts2_dam_layout, slots = 0;
    assert(MEM32(va + 40) >= 12 && MEM32(va + 24) >= 10);
    for (uint32_t i = 0; i < MEM32(va + 40); ++i)
        printf("%u ", MEM32(MEM32(va + 36) + 20*i + 4));
    for (uint32_t i = 0; i < MEM32(va + 24); ++i) {
        uint32_t p = MEM32(va + 20) + 32*i;
        if (MEM32(p + 4) == 2)
            slots |= 1u << MEM32(p + 8);
        printf("%u ", MEM32(p + 24));
    }
    assert(slots == 31);
    return 0;
}
