/**
 * Manual function overrides and ICALL diagnostics
 *
 * This file provides:
 *   - recomp_lookup_manual()  : intercept specific Xbox VAs with hand-written code
 *   - recomp_icall_fail_log() : log when an indirect call target can't be resolved
 *   - ICALL trace ring buffer  : globals used by the RECOMP_ICALL macro
 *
 * The recomp pipeline generates an auto-dispatch table (recomp_lookup) that
 * resolves most function addresses. recomp_lookup_manual() is called FIRST,
 * giving you a chance to override any function with a custom implementation.
 *
 * Common reasons to add manual overrides:
 *   - Trace a function to understand call flow (wrap the generated version)
 *   - Fix a function the lifter translated incorrectly
 *   - Stub out a function that crashes (return early, set eax to a safe value)
 *   - Redirect a function to a native implementation (e.g., skip CRT init)
 *   - Intercept D3D/audio calls for custom rendering or sound
 */

#include <stdio.h>
#include <stdint.h>
#include <stddef.h>   /* ptrdiff_t: not in stdlib.h off MSVC */
#include <stdlib.h>   /* getenv, exit: the spin verdict below */
#include <string.h>   /* strcmp: RECOMP_ICALL_FATAL */
#include <math.h>     /* tanf, atanf: the VR camera */
#include "xbox_vr.h"  /* xboxrecomp: VR on a Meta Quest (everywhere else: off) */
#include "ts2_menu_icon.h"  /* the VR menu's mark: the app's icon (scripts/make_menu_icon.py) */
#include <time.h>     /* clock: the VR research hooks */
#include <math.h>     /* sin, cos: the VR research hooks */

/* One diagnostic report, one piece.
 *
 * Each report below is a dozen fprintf calls and the CRT takes its lock per
 * call, so with more than one guest thread running the lines interleave in
 * the middle of a report. Dino Crisis 3 runs six workers once it is past its
 * menus, and its log came out like this:
 *
 *   callers: 0x004DB424 <- 0x002705B4 <- 0x002705B4[ICALL] unresolved jump
 *   target 0x41B0B870 -- 1 time(s) (total calls: 6930990)
 *
 * -- two threads' reports spliced together, with a caller list that stops
 * mid-sentence and an address that belongs to neither line as read. These
 * diagnostics exist to be read during exactly the multi-threaded bring-up
 * that breaks them.
 *
 * The CRT exposes the lock these calls were already taking one at a time, so
 * hold it across the whole report instead. */
#if defined(_MSC_VER)
#  define RECOMP_DIAG_LOCK()   _lock_file(stderr)
#  define RECOMP_DIAG_UNLOCK() _unlock_file(stderr)
#elif defined(__unix__) || defined(__APPLE__)
#  define RECOMP_DIAG_LOCK()   flockfile(stderr)
#  define RECOMP_DIAG_UNLOCK() funlockfile(stderr)
#else
#  define RECOMP_DIAG_LOCK()   ((void)0)
#  define RECOMP_DIAG_UNLOCK() ((void)0)
#endif

/* ── ICALL trace ring buffer ───────────────────────────────── */

/*
 * These globals are written by the RECOMP_ICALL macro (defined in
 * recomp_types.h) every time an indirect call is dispatched. When a
 * crash occurs, the VEH handler or recomp_icall_fail_log() can dump
 * the last 16 call targets to help you trace what happened.
 *
 * The runtime owns them: xbox_kernel defines all three in
 * src/kernel/xbox_memory_layout.c, and recomp_types.h declares them extern.
 * Declare, do not define -- a definition here as well is a duplicate symbol,
 * and a project copied from this template failed to link on all three:
 *
 *   xbox_memory_layout.obj : error LNK2005: g_icall_count already defined
 *                            in recomp_manual.obj
 */
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;
extern volatile uint64_t g_icall_count;

typedef void (*recomp_func_t)(void);

/* ── Register state (defined in xbox_memory_layout.c) ──────── */

/* The guest registers (g_eax, g_esp, g_icall_saved_esp, ...) are fields of
 * one thread-local struct, declared once in recomp_cpu.h, which the lifter
 * copies into gen/ beside the code it describes. Take them from there; never
 * redeclare one here. They used to be redeclared by hand, and a declaration
 * without the thread-local storage class linked and silently read other
 * storage, so every read got 0 -- which is why the log below once reported
 * no call site: not because the guest esp was stale, but because this file
 * was not reading the guest esp at all. The names are macros now, so a
 * redeclaration no longer compiles. */
#include "recomp/gen/recomp_cpu.h"

/* Thread-local storage for this file's own state (the call chain below). */
#if defined(_MSC_VER)
#  define RECOMP_MANUAL_TLS __declspec(thread)
#elif defined(__GNUC__) || defined(__clang__)
#  define RECOMP_MANUAL_TLS __thread
#else
#  define RECOMP_MANUAL_TLS _Thread_local
#endif

/* g_eax: recomp_cpu.h. */
/* The guest stack pointer. At the moment an indirect call is refused, the
 * caller has already pushed its guest return address, so the top of the
 * guest stack is the call site -- the one thing the old log did not say. */
/* g_esp: recomp_cpu.h. */
extern ptrdiff_t g_xbox_mem_offset;
/* The lifted code sections, so a value on the guest stack can be told
 * apart from data when naming the callers of a refused call. */
extern uint32_t g_xbox_code_lo;
extern uint32_t g_xbox_code_hi;
/* The esp the dispatch macro captured. Not g_esp, which is stale by the time
 * a refused call is reported. Zero when the title's generated header predates
 * this, and the log then says it has no callers rather than inventing them. */
/* g_icall_saved_esp: recomp_cpu.h. */
/* Which dispatch form was refused: 0 unknown, 1 call, 2 jump. Unknown
 * means this title was lifted before the macros published it. */
/* g_icall_dispatch_form: recomp_cpu.h. */

/* ── Manual function overrides ─────────────────────────────── */

/*
 * Return a function pointer to override the given Xbox VA, or NULL
 * to fall through to the auto-generated dispatch table.
 *
 * This is called on every indirect call (RECOMP_ICALL) and every
 * direct call through the dispatch table, so keep it fast. A chain
 * of if-statements on uint32_t compiles to a simple comparison
 * sequence; for large override tables, consider a sorted array
 * with binary search.
 *
 * Examples of common override patterns:
 *
 *   // Trace wrapper: log entry/exit around the generated function
 *   extern void sub_00012345(void);
 *   static void traced_sub_00012345(void) {
 *       fprintf(stderr, "[TRACE] sub_00012345 entered, eax=0x%08X\n", g_eax);
 *       sub_00012345();
 *       fprintf(stderr, "[TRACE] sub_00012345 returned, eax=0x%08X\n", g_eax);
 *   }
 *
 *   // Stub: skip a function entirely (return 0 in eax)
 *   static void stub_00067890(void) {
 *       g_eax = 0;
 *   }
 *
 *   // Fix: replace a broken lifted function with correct C
 *   static void fixed_sub_000ABCDE(void) {
 *       // Read arguments from stack/registers per calling convention
 *       uint32_t arg1 = g_ecx;
 *       uint32_t arg2 = MEM32(g_esp + 4);
 *       // ... correct implementation ...
 *       g_eax = result;
 *   }
 */
recomp_func_t recomp_lookup_manual(uint32_t xbox_va)
{
    /*
     * TODO: Add your overrides here. Examples:
     *
     * if (xbox_va == 0x00012345) return traced_sub_00012345;
     * if (xbox_va == 0x00067890) return stub_00067890;
     * if (xbox_va == 0x000ABCDE) return fixed_sub_000ABCDE;
     */

    (void)xbox_va;
    return (recomp_func_t)0;
}

/* ── ICALL failure logging ─────────────────────────────────── */

/*
 * Called when RECOMP_ICALL cannot resolve a target address.
 * This usually means one of:
 *   - A vtable dispatch to an address not in the dispatch table
 *   - A function pointer loaded from uninitialized or corrupt memory
 *   - A kernel thunk address that the bridge doesn't handle
 *
 * During early bring-up you will see many of these. Most are harmless
 * (the ICALL macro pops the dummy return address and continues).
 * Focus on the ones that cause crashes or incorrect behavior.
 */
void recomp_icall_fail_log(uint32_t va)
{
    /*
     * Rate-limited per target, reporting at 1, 10, 100 ...
     *
     * An unresolved target inside a loop is the normal case, not the rare
     * one: Mortal Kombat: Deadly Alliance produced 46843 of these for a
     * single address in one 30-second run, seventeen lines each. That buries
     * every other diagnostic in the log and says nothing the first report did
     * not. The progression is the useful part -- one line says a target was
     * never identified, a run of them says the title is stuck on it.
     */
    enum { SLOTS = 16 };
    static uint32_t seen[SLOTS];
    static uint64_t hits[SLOTS];
    static int count;
    int i;

    for (i = 0; i < count; i++)
        if (seen[i] == va)
            break;
    if (i == count) {
        if (count == SLOTS)
            return;
        seen[count] = va;
        hits[count] = 0;
        count++;
    }
    hits[i]++;
    {
        uint64_t n = hits[i];
        while (n >= 10 && n % 10 == 0)
            n /= 10;
        if (n != 1)
            return;
    }

    RECOMP_DIAG_LOCK();
    fprintf(stderr, "[ICALL] unresolved %starget 0x%08X -- %llu time(s) "
                    "(total calls: %llu)\n",
            g_icall_dispatch_form == 1 ? "call " :
            g_icall_dispatch_form == 2 ? "jump " : "",
            va, (unsigned long long)hits[i],
            (unsigned long long)g_icall_count);
    if (g_icall_dispatch_form == 2 && hits[i] == 1)
        fprintf(stderr, "  a jump, not a call: if this address is inside a "
                        "function rather than at its start, the guest is doing "
                        "its own control flow (a coroutine, a longjmp, or a "
                        "switch arm) and seeding it as a function will not "
                        "help\n");

    /*
     * Who called it. The lifted caller pushed its return address on the guest
     * stack, so code-range values above esp name the chain -- the same scan
     * the memory watchpoints use. It is a heuristic: stale return addresses
     * from earlier frames show up too, and the first entry is the reliable
     * one. It is still the difference between an address with no context and
     * a function to open, which is what an unresolved target needs.
     */
    {
        const uint8_t *stack = (const uint8_t *)g_xbox_mem_offset
                             + g_icall_saved_esp;
        int shown = 0;
        fprintf(stderr, "  callers:");
        for (i = 0; g_xbox_mem_offset && g_icall_saved_esp
                    && i < 160 && shown < 6; i++) {
            uint32_t v;
            memcpy(&v, stack + (size_t)i * 4, sizeof v);
            if (v >= g_xbox_code_lo && v < g_xbox_code_hi) {
                fprintf(stderr, "%s 0x%08X", shown ? " <-" : "", v);
                shown++;
            }
        }
        if (!shown)
            fprintf(stderr, " (none on the stack)");
        fprintf(stderr, "\n");
    }

    /* The recent-target ring buffer, once per address. What ran just before
     * an unresolved call is context for the first report and noise after. */
    if (hits[i] == 1) {
        fprintf(stderr, "  Recent ICALL targets:\n");
        for (i = 0; i < 16; i++) {
            int idx = (g_icall_trace_idx - 16 + i) & 15;
            if (g_icall_trace[idx])
                fprintf(stderr, "    [%2d] 0x%08X\n", i, g_icall_trace[idx]);
        }
    }
    RECOMP_DIAG_UNLOCK();
    fflush(stderr);
}
/* An indirect call whose target is not code: a null or wild function pointer.
 *
 * Skipping these is right -- calling a data address is worse -- but skipping
 * them *silently* is not. They almost always arrive inside a loop, so the
 * symptom is a hang with no output rather than a diagnosable null vtable call.
 *
 * Rate-limited per address: a spin can produce millions of these, and the
 * useful information is which addresses occur, not how often.
 */
void recomp_icall_not_code_log(uint32_t va, uint32_t saved_esp)
{
    /* A power of ten, because the rate limiter above only reaches this
     * function body at 1, 10, 100 ... and the verdict has to land on one of
     * those. A hundred thousand skips of one target is unambiguous: no title
     * makes progress through that. */
    enum { SLOTS = 16, SPIN_VERDICT = 100000 };
    static uint32_t seen[SLOTS];
    static uint64_t hits[SLOTS];
    static int count;
    static int said_it;   /* the verdict below is said once, not once per target */
    int i;

    for (i = 0; i < count; i++)
        if (seen[i] == va)
            break;
    if (i == count) {
        if (count == SLOTS)
            return;
        seen[count] = va;
        hits[count] = 0;
        count++;
    }
    hits[i]++;
    /* Report at 1, 10, 100, 1000 ... rather than once. A single line says a
     * wild pointer was skipped; the progression says it is being skipped in a
     * loop, which is the difference between a curiosity and the reason the
     * title is hung. */
    {
        uint64_t n = hits[i];
        while (n >= 10 && n % 10 == 0)
            n /= 10;
        if (n != 1)
            return;
    }
    {
        /* The call site, read off the guest stack. Without it the log
         * says a wild pointer was skipped but not by whom, and the
         * caller is the only thing that leads anywhere.
         *
         * It comes from the esp the dispatch macro captured, not from
         * g_esp. The lifted call site pushes its return address onto the
         * *local* esp and only syncs g_esp at certain points, so g_esp is
         * stale here -- it read 0 exactly when a null target most needed
         * explaining, which sent three rounds of Jet Set Radio Future
         * chasing inferences instead of a call site. saved_esp is the value
         * before that push, so the return address is the dword below it.
         *
         * Only for the call form. A tail jump pushes no return address, so
         * that dword is whatever the frame happened to leave there: Tony
         * Hawk's Pro Skater 2X reported "from 0x00000008" and then "from
         * 0x00000004" for the same million skipped calls, and both are
         * plainly not code. Printing a number that cannot be an address as
         * though it were the caller is worse than printing nothing, because
         * it is the one field a reader goes to next.
         *
         * So: name the form, and where the top of the stack cannot answer,
         * scan for code-range values the way the unresolved-target logger
         * above does. Stale return addresses from earlier frames come back
         * too and the first is the reliable one, but a list of real code
         * addresses is a place to start and 0x00000008 is not. */
        uint32_t caller = 0;
        if (g_icall_dispatch_form != 2 && saved_esp >= 4 && g_xbox_mem_offset)
            caller = *(const uint32_t *)((const uint8_t *)g_xbox_mem_offset
                                         + (saved_esp - 4));
        if (caller < g_xbox_code_lo || caller >= g_xbox_code_hi)
            caller = 0;
        RECOMP_DIAG_LOCK();
    fprintf(stderr, "[ICALL] target 0x%08X is not code -- skipped "
                        "%llu time(s) via a %s",
                va, (unsigned long long)hits[i],
                g_icall_dispatch_form == 2 ? "jump" : "call");
        if (caller)
            fprintf(stderr, " from 0x%08X", caller);
        fprintf(stderr, " (null or wild function pointer, at call #%llu)\n",
                (unsigned long long)g_icall_count);

        /* The stack scan, once per address: the same heuristic the
         * unresolved-target logger uses, and the only thing that names a
         * caller when the return address is not where it should be. */
        if (hits[i] == 1) {
            const uint8_t *stack = (const uint8_t *)g_xbox_mem_offset
                                 + saved_esp;
            int shown = 0, k;
            fprintf(stderr, "  callers:");
            for (k = 0; g_xbox_mem_offset && saved_esp
                        && k < 160 && shown < 6; k++) {
                uint32_t v;
                memcpy(&v, stack + (size_t)k * 4, sizeof v);
                if (v >= g_xbox_code_lo && v < g_xbox_code_hi) {
                    fprintf(stderr, "%s 0x%08X", shown ? " <-" : "", v);
                    shown++;
                }
            }
            if (!shown)
                fprintf(stderr, " (none on the stack)");
            fprintf(stderr, "\n");
        }

        /* RECOMP_ICALL_FATAL=1: fault here instead of skipping, so the crash
         * handler prints the guest call stack that reached this call.
         *
         * The caller printed above is read from the top of the guest stack,
         * which is right only when the lifted call site pushed a return
         * address there and nothing has since moved esp. When it reads 0 --
         * exactly the case where a null target most needs explaining -- the
         * line says a wild pointer was skipped and nothing about by whom. A
         * deliberate fault costs the run and buys the backtrace. */
        {
            static int fatal = -1;
            if (fatal < 0) {
                const char *v = getenv("RECOMP_ICALL_FATAL");
                fatal = v && *v && strcmp(v, "0") != 0;
            }
            if (fatal) {
                fprintf(stderr, "[ICALL] RECOMP_ICALL_FATAL: faulting here for "
                                "a backtrace\n");
                fflush(stderr);
                *(volatile int *)0 = 1;
            }
        }
    }

    /* Past a certain count this stops being a warning and becomes a verdict.
     *
     * A skipped call sets eax to 0 and returns. Zero is a fine answer for a
     * null function pointer in most code -- it reads as NULL, false, or
     * nothing -- but it is also S_OK, so in COM-shaped code a loop that
     * repeats while the result is non-negative can never leave. Panzer
     * Dragoon Orta hung exactly there, three billion skips in forty seconds,
     * with no frame ever presented.
     *
     * The value is deliberately left alone: there is no return value that is
     * right for both conventions, and guessing failure would break the
     * callers for which zero is correct. What can be fixed is the silence.
     * Say plainly that the title is hung, once, and say what to do about it.
     */
    if (hits[i] == SPIN_VERDICT && !said_it) {
        said_it = 1;
        fprintf(stderr,
            "[ICALL] ^^ this is a hang, not slow progress. One target has been\n"
            "        skipped %d times. The skip returns eax = 0, which is also\n"
            "        S_OK, so a loop testing for a non-negative result will\n"
            "        never exit. Try `py -3 -m tools.seed_from_log <log>` to\n"
            "        recover the target as a function, and read\n"
            "        docs/technical/memory-watchpoints.md for who wrote the\n"
            "        pointer. Set RECOMP_ICALL_SPIN_FATAL=1 to stop here\n"
            "        instead of spinning.\n", SPIN_VERDICT);
        fflush(stderr);
        if (getenv("RECOMP_ICALL_SPIN_FATAL")) {
            fprintf(stderr, "[ICALL] RECOMP_ICALL_SPIN_FATAL is set; exiting.\n");
            fflush(stderr);
            exit(3);
        }
    }
    RECOMP_DIAG_UNLOCK();
    fflush(stderr);
}


/* ── TimeSplitters 2: the widescreen camera ───────────────── */

/*
 * TimeSplitters 2 has no 16:9 mode. The toolkit's Hor+ (RECOMP_HOR_PLUS)
 * widens it by scaling the projection register as it is uploaded, but the
 * game culls against its own numbers: past the old 4:3 edges, and through
 * doorways, whole pieces of the level were missing and the sky showed
 * through the walls.
 *
 * The in-game camera is set up in one place, camera_setup(near, far,
 * aspect, fov_degrees). It turns the aspect into the screen's
 * (aspect * width / height), builds the projection from it with
 * build_projection(out, aspect, fovy, near, far), and stores tan(fov/2) at
 * camera+0x31C and aspect * tan(fov/2) -- the horizontal half-width the
 * culling uses -- at camera+0x320. Widening the aspect argument on the
 * way in widens both, so what is drawn and what is kept agree.
 *
 * Only this camera: the other callers of build_projection are the front
 * end's 3D (character select and the like), which is kept at 4:3.
 *
 * Names like camera_setup are the game's functions by what they do. Where
 * each one is depends on the release: each release's
 * config/<region>/overrides.inc wraps its own with the hooks in this file
 * (see the end of it), so nothing in this file is an address.
 */
/* xboxrecomp src/d3d/d3d8_xbox.h */
extern float xbox_D3D8ClaimHorPlus(void);
extern void  xbox_D3D8SetWideFrames(int wide);

#define TS2_MEMF(a) (*(volatile float *)((uintptr_t)(uint32_t)(a) + g_xbox_mem_offset))

/* The factor to multiply the camera's aspect by: 1 when no wider view is
 * wanted, 4/3 for the usual Hor+ 0.75. Claiming it stops the toolkit
 * scaling the register as well, which would widen the view twice. */
static float ts2_camera_widen(void)
{
    static float widen;

    if (widen == 0.0f) {
        float factor = xbox_D3D8ClaimHorPlus();

        widen = (factor > 0.0f && factor != 1.0f) ? 1.0f / factor : 1.0f;
    }
    return widen;
}

/* What the frame now being drawn has run, for the choice below. */
static int g_ts2_frame_camera, g_ts2_frame_front_end;
/* The pause menu drawn this frame, and how many frames on it is still
 * counted as up (ts2_present). Its sign is its ring of health and armour
 * arcs, sub_000D1DD0, which every one of its pages draws every frame it
 * is shown. In a network game the menu does not pause the game: its clock
 * runs, so the view stays in stereo with the menu over the world
 * (ts2_vr_playing), and VR is told the game's menu is up
 * (xbox_vr_set_title_menu): the controllers are the plain pad, so A
 * chooses (in play A tapped is the next weapon, the menu's next page, and
 * Quit could not be chosen), and the guns stay where the game draws them,
 * with the menu's bars, which the renderer takes for the gun by their
 * near plane and moved with the hand. Counted up for three frames after
 * the last ring, so a frame without it (a page changing) does not hand
 * the controls back for a frame. */
static int g_ts2_frame_pause_menu, g_ts2_pause_menu;

static void ts2_pause_ring(void (*ring)(void))
{
    g_ts2_frame_pause_menu = 1;
    ring();
}
/* A security camera's view on screen this frame (its frame's 2D, k_ts2_vr_
 * seccam, seen in ts2_ui_reserve), and how many frames on it is still
 * counted as up (ts2_present). */
static int g_ts2_frame_seccam, g_ts2_seccam;
static void ts2_vr_note_framed_view(void);  /* the log line when one starts (below) */
static void ts2_vr_note_state(void);        /* the player's state, on change (below) */
extern const uint32_t k_ts2_vr_seccam[];

/* VR: an in-level scene that cuts away from the player (Chicago's phone
 * calls) kept in the player's own view (ts2_vr_scene_camera). Each
 * release's, in overrides.inc; level 0 means not found there. */
typedef struct {
    uint32_t level;             /* the level number's global */
    uint32_t chicago;           /* Chicago's number in it */
    uint32_t phones[6];         /* the phone calls' camera sequences (descriptors), 0-ended */
    uint32_t letterbox[5];      /* the HUD's letterbox bars, by site, 0-ended */
    void   (*find_object)(void);    /* (id): a level object by its id */
    void   (*phone_call)(void);     /* esi the character, edi the booth: the call starts */
} Ts2Scene;
extern const Ts2Scene k_ts2_scene;
static int g_ts2_vr_scene;      /* frames left of a scene kept first person (ts2_vr_scene_camera) */
static unsigned g_ts2_hud_frame;    /* presents, for the ammo counters' spent rounds (ts2_vr_hud_ammo) */
static int ts2_vr_scene_test(void);
extern const uint32_t k_ts2_vr_cursor[];   /* MapMaker's editor state and screen origin (ts2_vr_cursor_move) */
extern const uint32_t k_ts2_vr_fists[];    /* fists_update, its punch query's return (ts2_vr_fists) */
extern void (*const k_ts2_vr_melee_fn[])(void);  /* the punch's hit, called for a gun's (ts2_vr_gun_melee) */
extern const uint32_t k_ts2_vr_melee[];    /* the world's tick, the game mode, the punch's constants */
static void ts2_vr_gun_melee(uint32_t player);  /* a gun swung as a punch (hand 1's update) */
static int ts2_vr_melee_test(void);        /* RECOMP_TS2_VR_MELEE_TEST (research) */
static int ts2_vr_hand_world(uint32_t player, int vr_hand, float reach_m, float out[3]);
extern const uint32_t k_ts2_vr_crouch[];   /* the crouch's two pad queries' returns (ts2_vr_crouch_query) */
extern const uint32_t k_ts2_vr_haptics[];  /* the hand reload's return, the weapon switch's (ts2_play_reload) */
extern const uint32_t k_ts2_snow[];        /* the views' post-effect records (ts2_snow_draw); 0: no snow hook */
extern const uint32_t k_ts2_vr_sway[];     /* the constant taken from a gun's roll (ts2_vr_hand_update_still) */
extern const uint32_t k_ts2_vr_lights[];   /* the glow drawer, the light test's site (ts2_vr_own_glows) */
static int ts2_vr_own(void);               /* VR's own lights in use (ts2_vr_own_glows) */
static void ts2_vr_flash_add(const float pos[3]);   /* a shot's flash of light (ts2_vr_shot) */
unsigned long hle_d3d8_shadow_swaps(void);          /* the frame count (research logs) */
static int g_ts2_vr_punch_now;             /* answer fists_update's start query: punch (ts2_vr_fists) */
static int g_ts2_vr_in_fists;              /* fists_update is running for player 1 (ts2_vr_fists) */
static int g_ts2_vr_fist_capture;          /* a hidden punch is playing to take the fists' pose */
static uint32_t g_ts2_vr_fist_pose_n;      /* nodes in the fists' pose taken (ts2_vr_fist_anim), 0 none */
static int ts2_vr_punch_test(void);        /* RECOMP_TS2_VR_PUNCH_TEST: 0, 1 throws, 2 fists shown */

static float ts2_vr_cull_fov(void);
static int ts2_vr_stereo_now(void);

/* The camera widened for VR (ts2_camera_setup): what its pixels-per-unit
 * scale is to be multiplied by once the camera update has worked it out
 * from the unwidened field of view (ts2_camera_update), or 0. */
static float g_ts2_vr_px_scale;
/* ... and, for as long as the camera stays widened, what a glow's size in
 * pixels is multiplied by before the game rounds it (ts2_vr_glow_add), and
 * the renderer divides by again: 1 / that scale, or 1. */
static float g_ts2_vr_glow_mul = 1.0f;
/* The VR menu's GLOW SIZE: the lights' glows this many times the size the
 * game gives them (ts2_vr_glow_add). */
static float g_ts2_vr_glow_size = 1.5f;

static int ts2_cam_to_texture(void);

static void ts2_camera_setup(void (*camera_setup)(void))
{
    float widen = ts2_camera_widen();
    static int force = -1;

    if (force < 0) {
        /* RECOMP_TS2_VR_FORCE_CULL=1 (research): the VR camera below without
         * a headset, to see on a flat screen what it changes. */
        const char *v = getenv("RECOMP_TS2_VR_FORCE_CULL");
        force = v && *v && strcmp(v, "0") != 0;
    }
    /* A camera whose view goes into a texture (Siberia's steam window, a
     * monitor's picture: ts2_cam_to_texture) is built as the game builds
     * it for the eyes: drawn flat into its corner (ts2_camera_draw), it
     * would show the 140-degree square view the widening below makes, and
     * it must not set the player's camera's pixel scale and sprite
     * globals either. Flat, it keeps the 4:3 widening as before. */
    if ((ts2_vr_stereo_now() || force) && ts2_cam_to_texture()) {
        camera_setup();
        return;
    }
    if ((ts2_vr_stereo_now() || force) && ts2_vr_cull_fov() > TS2_MEMF(g_esp + 0x10)) {
        /* VR: the eyes are drawn through their own lenses' projection
         * (xboxrecomp src/vr), and the head can look further round than
         * the game's camera does, so the camera this builds -- its
         * projection, which is also what the game culls by -- is made wide
         * and square: what either eye can see is kept. The eyes undo any
         * projection exactly, but the game also sizes some things in
         * pixels from its field of view alone (camera+0x268, ts2_camera_
         * update): that is put right after. The menu's VIEW WIDTH changes
         * the width; at or below the game's own the camera is left alone. */
        float fov = TS2_MEMF(g_esp + 0x10), wide = ts2_vr_cull_fov();

        g_ts2_vr_px_scale = tanf(fov * 0.5f * 0.0174533f) / tanf(wide * 0.5f * 0.0174533f);
        /* The glows: the game sizes a lamp's in whole console pixels from
         * its distance (not from this camera), a few pixels for a far lamp.
         * They are sized this many times larger before the rounding
         * (ts2_vr_glow_add), and the renderer shrinks them about their
         * middle to the console's size in this camera's pixels. */
        g_ts2_vr_glow_mul = 1.0f / g_ts2_vr_px_scale;
        xbox_vr_set_sprite_scale(g_ts2_vr_px_scale);
        TS2_MEMF(g_esp + 0x0C) = 1.0f;
        TS2_MEMF(g_esp + 0x10) = wide;
    } else {
        g_ts2_vr_glow_mul = 1.0f;
        if (ts2_vr_stereo_now())
            xbox_vr_set_sprite_scale(1.0f);  /* VIEW WIDTH at the game's own */
        if (widen != 1.0f && !(xbox_vr_enabled() && g_ts2_seccam))   /* 4:3 (ts2_present) */
            TS2_MEMF(g_esp + 0x0C) *= widen;   /* [esp] is the return address */
    }
    camera_setup();
    g_ts2_frame_camera = 1;                /* see ts2_present below */
}

/*
 * The front end at 4:3, if asked (RECOMP_TS2_MENUS=43 below). It is laid
 * out for 4:3 and mixes 3D backdrops with 2D panels; left to the
 * renderer's width guess its pieces juddered between stretched and
 * squeezed as they animated. The placement table below fixes that, and
 * this is the fallback: the front end shown at 4:3 between bars, as the
 * console drew it, and the levels and their cutscenes at 16:9.
 *
 * Which screen a frame belongs to, traced frame by frame through a run:
 *
 *   menus, story level select   in-game camera + front_end_scene
 *   in-engine cutscenes         in-game camera
 *   playing                     in-game camera
 *   loading screens             neither
 *
 * front_end_scene sets up the front end's own 3D scene (it builds a
 * camera of its own). The front end draws its backdrop through the
 * in-game camera as well, hence the pair.
 *
 * present is the game's once-a-frame present (it calls
 * D3DDevice_Swap). After a frame is presented, the next is given the shape
 * the finished one called for: a frame's own draws are not all in yet
 * when it starts, and a screen lasts many frames, so the only cost is one
 * frame at each change, which falls on a fade or a load.
 */
static void ts2_front_end_scene(void (*front_end_scene)(void))
{
    g_ts2_frame_front_end = 1;
    front_end_scene();
}

/*
 * RECOMP_TS2_MENUS / ts2_menus = wide (the default) lays the front end out
 * for 16:9 with the placement table below, so every screen is widescreen;
 * 43 keeps the front end and the loading screens at 4:3 between bars, as
 * above.
 */
extern const char *recomp_config_lookup(const char *env_name, const char *key);

static int ts2_menus_wide(void)
{
    static int wide = -1;

    if (wide < 0) {
        const char *v = recomp_config_lookup("RECOMP_TS2_MENUS", "ts2_menus");

        wide = !(v && (!strcmp(v, "43") || !strcmp(v, "4:3")));
        fprintf(stderr, "[TS2-UI] menus %s (RECOMP_TS2_MENUS=wide|43)\n",
                wide ? "laid out for 16:9" : "at 4:3");
    }
    return wide;
}

/*
 * Frame interpolation (xboxrecomp hle_d3d8_interp.c, RECOMP_FRAME_INTERP)
 * blends the matrices in TS2's vertex constants, measured from captures:
 * c60-c63 hold the projection alone, set once or twice a frame; c64-c67
 * the model-view of each object; c68-c75 the second and third matrices of
 * a skinned piece's palette. All affine, rows with (0,0,0,1) last. Said
 * once, at the first present, which is before any level is drawn.
 */
extern void xbox_D3D8SetInterpRegisters(int projection, int affine_first, int affine_count);

static void ts2_vr_frame(void);   /* VR research hooks, below; nothing unless asked */

static void ts2_mm_dump(void);    /* RECOMP_TS2_MM_DUMP (research, below) */
static void ts2_mapgen_poll(void);    /* the MapMaker randomizer's GENERATE (below) */
static void ts2_mapgen_menu(void);
static void ts2_cheats_menu(void);    /* the cheats' rows, on GAMEPLAY (below) */
static void ts2_cheats_frame(void);
static void ts2_options_menu(void);   /* the game's options' rows, on AUDIO, COMFORT, HUD, RULES (below) */
static void ts2_options_poll(void);
static void ts2_menu_tick(void);      /* what runs while the VR menu holds the game */

static void ts2_rooms_frame(void);   /* ROOM ECHO, below the randomizer's level globals */
static void ts2_vr_lamps_new_level(uint32_t level);   /* OUTDOOR LIGHTS OUT (ts2_vr_outdoor_lamps) */
static int  ts2_vr_bright_outdoors(uint32_t level);   /* ... its levels (k_ts2_bright_outdoors) */

/* VR: the Sniper Rifle's grip, closed underneath. The held model
 * (ob/guns/sniperrifle_ph.xbr in gun.pak, byte for byte the same in both
 * releases) is open under its stock and pistol grip, from the butt to the
 * trigger: the TV view never showed that side, and in the hand the player
 * looks into the gun and through it. 27 triangles over the opening's own
 * rim vertices (no vertex added) close it, the least area that spans the
 * rim, wound as its neighbours. Each run's face list (docs/formats/xbr.md)
 * is the key, and the triangles go with the run whose texture they take. The
 * game does not hand the file's list to DrawIndexedVertices: its model draw
 * (USA sub_001BBE90) copies it into its own batch (0x46B310) with the
 * piece's place in the vertex buffer added to every index, and the batch
 * flush (sub_001C98AF) draws runs that follow in one state together. So the
 * key ignores that constant and is looked for anywhere in a draw; the faces
 * take the same constant. The keys were checked against every listed run of
 * all 30 held guns. The triangles: the receiver's
 * (material 2), the stock's (4) and the grip's (7), each corner the copy of
 * its vertex in that run. Indices are into the section's vertices, as the
 * lists' are. Nothing else on this gun changes. */
static const uint16_t k_ts2_sniper_grip_receiver[] = {   /* material 2 run */
    1139, 1137, 1044,  1137, 1042, 1044,
};
static const uint16_t k_ts2_sniper_grip_stock[] = {      /* material 4 run */
    1587, 1578, 1589,  1578, 1576, 1589,  1576, 1584, 1589,  1648, 1595, 1780,
    1595, 1593, 1780,  1648, 1621, 1595,  1621, 1597, 1595,  1621, 1606, 1597,
    1606, 1662, 1597,  1662, 1664, 1597,  1664, 1666, 1597,
};
static const uint16_t k_ts2_sniper_grip_grip[] = {       /* material 7 run */
    1715, 1792, 1751,  1792, 1753, 1751,  1792, 1794, 1753,  1794, 1741, 1753,
    1794, 1796, 1741,  1796, 1706, 1741,  1796, 1798, 1706,  1798, 1705, 1706,
    1798, 1723, 1705,  1723, 1780, 1705,  1723, 1694, 1780,  1694, 1693, 1780,
    1693, 1806, 1780,  1811, 1778, 1780,
};

/* VR: more grips closed the same way, on the guns below: the parts nearest
 * the player that the TV view never showed, the handles' and grips'
 * undersides. Each is the least-area cover over an opening's own rim, split
 * between the runs that border it, keyed by the run's face list as above;
 * found and checked offline from the disc's models (from below and behind
 * the openings close; from the game's own camera nothing changes but a
 * grip's bottom tip, which the TV frame never showed). Trigger slots, tops,
 * and openings whose cover would lie on a surface already there are left as
 * they are. */
/* Garrett Revolver (magnum_ph.xbr): the grip is two wooden sides with nothing
 * between them down its back, under it and up its front (one 12-edge rim).
 * A strap closes it: six rungs from side to side along the rim, each bowed
 * out by a fifth of its half width, so the grip is round in section. (The
 * least-area cover of that rim was a few large flat faces that stood out
 * from the grip.) */
static const XboxVrGunVertex k_ts2_magnum_grip_v[] = {   /* the wood's run: a strap of 5 by 6 vertices round the grip */
    { 489, { 0.01250f, -0.05156f, -0.07812f }, { 0.4040f, 0.1300f } },
    { 489, { 0.00625f, -0.05156f, -0.07812f }, { 0.4040f, 0.3150f } },
    { 489, { 0.00000f, -0.05156f, -0.07812f }, { 0.4040f, 0.5000f } },
    { 984, { -0.00625f, -0.05156f, -0.07812f }, { 0.4040f, 0.6850f } },
    { 984, { -0.01250f, -0.05156f, -0.07812f }, { 0.4040f, 0.8700f } },
    { 1050, { 0.02969f, -0.07031f, -0.06094f }, { 0.4820f, 0.1300f } },
    { 1050, { 0.01484f, -0.07438f, -0.06487f }, { 0.4820f, 0.3150f } },
    { 1050, { 0.00000f, -0.07500f, -0.06548f }, { 0.4820f, 0.5000f } },
    { 986, { -0.01484f, -0.07438f, -0.06487f }, { 0.4820f, 0.6850f } },
    { 986, { -0.02969f, -0.07031f, -0.06094f }, { 0.4820f, 0.8700f } },
    { 1045, { 0.02969f, -0.10000f, -0.02812f }, { 0.6178f, 0.1300f } },
    { 1045, { 0.01484f, -0.10411f, -0.03201f }, { 0.6178f, 0.3150f } },
    { 1045, { 0.00000f, -0.10475f, -0.03261f }, { 0.6178f, 0.5000f } },
    { 1011, { -0.01484f, -0.10411f, -0.03201f }, { 0.6178f, 0.6850f } },
    { 1011, { -0.02969f, -0.10000f, -0.02812f }, { 0.6178f, 0.8700f } },
    { 1027, { 0.01875f, -0.12344f, -0.00469f }, { 0.7195f, 0.1300f } },
    { 1027, { 0.00938f, -0.12681f, -0.00350f }, { 0.7195f, 0.3150f } },
    { 1027, { 0.00000f, -0.12733f, -0.00332f }, { 0.7195f, 0.5000f } },
    { 1012, { -0.00938f, -0.12681f, -0.00350f }, { 0.7195f, 0.6850f } },
    { 1012, { -0.01875f, -0.12344f, -0.00469f }, { 0.7195f, 0.8700f } },
    { 1026, { 0.01875f, -0.09063f, -0.00156f }, { 0.8206f, 0.1300f } },
    { 1026, { 0.00938f, -0.09149f, 0.00190f }, { 0.8206f, 0.3150f } },
    { 1026, { 0.00000f, -0.09163f, 0.00244f }, { 0.8206f, 0.5000f } },
    { 1010, { -0.00938f, -0.09149f, 0.00190f }, { 0.8206f, 0.6850f } },
    { 1010, { -0.01875f, -0.09063f, -0.00156f }, { 0.8206f, 0.8700f } },
    { 1030, { 0.01875f, -0.06719f, 0.00938f }, { 0.9000f, 0.1300f } },
    { 1030, { 0.00938f, -0.06719f, 0.00938f }, { 0.9000f, 0.3150f } },
    { 1030, { 0.00000f, -0.06719f, 0.00938f }, { 0.9000f, 0.5000f } },
    { 467, { -0.00938f, -0.06719f, 0.00938f }, { 0.9000f, 0.6850f } },
    { 467, { -0.01875f, -0.06719f, 0.00938f }, { 0.9000f, 0.8700f } },
};
static const uint16_t k_ts2_magnum_grip[] = {
    0x8000, 0x8006, 0x8001, 0x8000, 0x8005, 0x8006, 0x8001, 0x8007, 0x8002, 0x8001, 0x8006, 0x8007,
    0x8002, 0x8008, 0x8003, 0x8002, 0x8007, 0x8008, 0x8003, 0x8009, 0x8004, 0x8003, 0x8008, 0x8009,
    0x8005, 0x800B, 0x8006, 0x8005, 0x800A, 0x800B, 0x8006, 0x800C, 0x8007, 0x8006, 0x800B, 0x800C,
    0x8007, 0x800D, 0x8008, 0x8007, 0x800C, 0x800D, 0x8008, 0x800E, 0x8009, 0x8008, 0x800D, 0x800E,
    0x800A, 0x8010, 0x800B, 0x800A, 0x800F, 0x8010, 0x800B, 0x8011, 0x800C, 0x800B, 0x8010, 0x8011,
    0x800C, 0x8012, 0x800D, 0x800C, 0x8011, 0x8012, 0x800D, 0x8013, 0x800E, 0x800D, 0x8012, 0x8013,
    0x800F, 0x8015, 0x8010, 0x800F, 0x8014, 0x8015, 0x8010, 0x8016, 0x8011, 0x8010, 0x8015, 0x8016,
    0x8011, 0x8017, 0x8012, 0x8011, 0x8016, 0x8017, 0x8012, 0x8018, 0x8013, 0x8012, 0x8017, 0x8018,
    0x8014, 0x801A, 0x8015, 0x8014, 0x8019, 0x801A, 0x8015, 0x801B, 0x8016, 0x8015, 0x801A, 0x801B,
    0x8016, 0x801C, 0x8017, 0x8016, 0x801B, 0x801C, 0x8017, 0x801D, 0x8018, 0x8017, 0x801C, 0x801D,
};
/* Luger (luger_ph.xbr): one 31-edge opening from the bottom of the grip up its
 * front and along the frame's underside to the trigger guard (it also runs
 * along the frame's top under the barrel, where the new faces stay hidden). */
static const XboxVrGunVertex k_ts2_luger_grip_m1_v[] = {   /* the wood's run; texture coordinates by position */
    { 443, { 0.01953f, -0.11719f, -0.07031f }, { 0.8325f, 0.6963f } },
    { 444, { 0.01953f, -0.12500f, -0.04004f }, { 0.7660f, 0.4042f } },
    { 445, { 0.01172f, -0.00391f, 0.03711f }, { 0.1543f, 0.7054f } },
    { 446, { 0.01172f, -0.03125f, 0.03711f }, { 0.2400f, 0.5026f } },
    { 448, { 0.01172f, -0.03711f, 0.03125f }, { 0.2760f, 0.5045f } },
    { 449, { 0.01172f, -0.14160f, -0.02051f }, { 0.7593f, 0.1300f } },
    { 450, { 0.01172f, -0.11719f, -0.09277f }, { 0.9000f, 0.8700f } },
    { 460, { -0.01953f, -0.12500f, -0.04004f }, { 0.7660f, 0.4042f } },
    { 461, { -0.01953f, -0.11719f, -0.07031f }, { 0.8325f, 0.6963f } },
    { 462, { -0.01172f, -0.00391f, 0.03711f }, { 0.1543f, 0.7054f } },
    { 463, { -0.01172f, -0.03125f, 0.03711f }, { 0.2400f, 0.5026f } },
    { 465, { -0.01172f, -0.03711f, 0.03125f }, { 0.2760f, 0.5045f } },
    { 467, { -0.01172f, -0.14160f, -0.02051f }, { 0.7593f, 0.1300f } },
    { 469, { -0.01172f, -0.11719f, -0.09277f }, { 0.9000f, 0.8700f } },
};
static const uint16_t k_ts2_luger_grip_m1[] = {
    0x8000, 0x8008, 0x8006, 0x8008, 0x800D, 0x8006, 0x8000, 0x8001, 0x8008, 0x8001, 0x8007, 0x8008,
    0x8001, 0x8005, 0x8007, 0x8005, 0x800C, 0x8007, 0x8005, 0x8004, 0x800C, 0x8004, 0x800B, 0x800C,
    0x8004, 0x8003, 0x800B, 0x8003, 0x800A, 0x800B, 0x8003, 0x8002, 0x800A, 0x8002, 0x8009, 0x800A,
};
static const uint16_t k_ts2_luger_grip_m2[] = {   /* material 2 run */
    180, 182, 171,  182, 169, 171,  182, 181, 169,  181, 203, 169,
    203, 237, 169,  237, 258, 169,  258, 259, 169,  259, 290, 169,
    237, 152, 258,  150, 260, 258,  150, 262, 260,  237, 235, 152,
    235, 233, 152,  205, 236, 203,
};
static const uint16_t k_ts2_luger_grip_m5[] = {   /* material 5 run */
    152, 150, 258,
};
/* Silenced Luger (silencedluger_ph.xbr): the bottom of the grip (12 edges) and
 * the frame's underside in front of it (22 edges). */
static const XboxVrGunVertex k_ts2_sluger_grip_m1_v[] = {   /* the wood's run; texture coordinates by position */
    { 528, { 0.01367f, -0.12500f, -0.04004f }, { 0.7341f, 0.4138f } },
    { 533, { 0.00879f, -0.03711f, 0.03125f }, { 0.1943f, 0.6213f } },
    { 534, { 0.00879f, -0.14160f, -0.02051f }, { 0.7166f, 0.1300f } },
    { 538, { 0.01367f, -0.11719f, -0.07031f }, { 0.8187f, 0.7035f } },
    { 540, { 0.00879f, -0.11719f, -0.09277f }, { 0.9000f, 0.8700f } },
    { 541, { -0.01367f, -0.11719f, -0.07031f }, { 0.8187f, 0.7035f } },
    { 546, { -0.00879f, -0.14160f, -0.02051f }, { 0.7166f, 0.1300f } },
    { 548, { -0.01367f, -0.12500f, -0.04004f }, { 0.7341f, 0.4138f } },
    { 552, { -0.00879f, -0.11719f, -0.09277f }, { 0.9000f, 0.8700f } },
    { 555, { -0.00879f, -0.03711f, 0.03125f }, { 0.1943f, 0.6213f } },
    { 556, { -0.00879f, -0.03125f, 0.03711f }, { 0.1543f, 0.6270f } },
    { 569, { 0.00879f, -0.03125f, 0.03711f }, { 0.1543f, 0.6270f } },
};
static const uint16_t k_ts2_sluger_grip_m1[] = {
    0x8009, 0x8001, 0x800A, 0x8001, 0x800B, 0x800A, 0x8009, 0x8006, 0x8001, 0x8006, 0x8002, 0x8001,
    0x8006, 0x8007, 0x8002, 0x8007, 0x8000, 0x8002, 0x8007, 0x8005, 0x8000, 0x8005, 0x8003, 0x8000,
    0x8005, 0x8008, 0x8003, 0x8008, 0x8004, 0x8003,
};
static const uint16_t k_ts2_sluger_grip_m2[] = {   /* material 2 run */
    435, 434, 101,  434, 525, 101,  525, 412, 384,  434, 433, 525,
    433, 411, 525,  433, 280, 411,  280, 272, 411,  272, 321, 411,
    321, 199, 411,  321, 381, 199,  321, 342, 381,  342, 344, 381,
    321, 176, 342,  174, 346, 342,  174, 347, 346,  321, 320, 176,
    320, 316, 176,  280, 270, 272,
};
static const uint16_t k_ts2_sluger_grip_m5[] = {   /* material 5 run */
    525, 103, 101,  176, 174, 342,
};
/* Tommy Gun (tommygun_ph.xbr): the bottom of the rear grip (22 edges), the
 * receiver's back end underneath (10) and the underside between the grip and
 * the drum (14). Its front grip is left as it is: its front is open too, but
 * a cover there lies on the side the game's own camera shows. */
static const XboxVrGunVertex k_ts2_tommy_grip_m2_v[] = {   /* the wood's run; texture coordinates by position */
    { 1, { -0.01367f, 0.00000f, -0.02461f }, { 0.5645f, 0.1539f } },
    { 3, { -0.01367f, -0.02598f, -0.03281f }, { 0.5253f, 0.2987f } },
    { 4, { -0.01367f, -0.04375f, -0.05195f }, { 0.4460f, 0.3922f } },
    { 5, { 0.01367f, 0.00000f, -0.08340f }, { 0.3373f, 0.1318f } },
    { 6, { 0.01367f, 0.00000f, -0.02461f }, { 0.5659f, 0.1557f } },
    { 8, { 0.01367f, -0.02598f, -0.03281f }, { 0.5267f, 0.3005f } },
    { 9, { 0.01367f, -0.04375f, -0.05195f }, { 0.4474f, 0.3940f } },
    { 12, { -0.01367f, -0.10254f, -0.13672f }, { 0.1000f, 0.6928f } },
    { 18, { -0.01367f, 0.00000f, -0.08340f }, { 0.3359f, 0.1300f } },
    { 24, { 0.01367f, -0.10254f, -0.13672f }, { 0.1014f, 0.6946f } },
    { 27, { -0.01094f, -0.07109f, 0.06426f }, { 0.8904f, 0.5955f } },
    { 28, { -0.01094f, -0.12168f, 0.02598f }, { 0.7275f, 0.8683f } },
    { 29, { -0.01641f, -0.06562f, 0.06426f }, { 0.8916f, 0.5640f } },
    { 30, { -0.01641f, -0.11621f, 0.01504f }, { 0.6862f, 0.8323f } },
    { 32, { -0.01641f, -0.09434f, -0.03418f }, { 0.5009f, 0.6876f } },
    { 34, { -0.01094f, -0.09434f, -0.04375f }, { 0.4639f, 0.6841f } },
    { 36, { 0.01504f, -0.09434f, -0.04375f }, { 0.4653f, 0.6858f } },
    { 38, { 0.02051f, -0.09434f, -0.03418f }, { 0.5028f, 0.6900f } },
    { 39, { 0.02051f, -0.11621f, 0.01504f }, { 0.6881f, 0.8347f } },
    { 40, { 0.01504f, -0.02051f, 0.00000f }, { 0.6559f, 0.2827f } },
    { 42, { 0.02051f, -0.02051f, 0.01094f }, { 0.6987f, 0.2875f } },
    { 44, { 0.02051f, -0.02051f, 0.03691f }, { 0.7998f, 0.2981f } },
    { 45, { 0.02051f, -0.02598f, 0.05332f }, { 0.8620f, 0.3359f } },
    { 47, { 0.02051f, -0.04238f, 0.06426f }, { 0.9000f, 0.4339f } },
    { 53, { 0.02051f, -0.06562f, 0.06426f }, { 0.8935f, 0.5664f } },
    { 55, { 0.01504f, -0.07109f, 0.06426f }, { 0.8917f, 0.5972f } },
    { 56, { 0.01504f, -0.12168f, 0.02598f }, { 0.7288f, 0.8700f } },
    { 65, { -0.01641f, -0.04238f, 0.06426f }, { 0.8981f, 0.4315f } },
    { 67, { -0.01641f, -0.02598f, 0.05332f }, { 0.8601f, 0.3335f } },
    { 69, { -0.01641f, -0.02051f, 0.03691f }, { 0.7979f, 0.2957f } },
    { 70, { -0.01641f, -0.02051f, 0.01094f }, { 0.6968f, 0.2851f } },
    { 79, { -0.01094f, -0.02051f, 0.00000f }, { 0.6546f, 0.2810f } },
};
static const uint16_t k_ts2_tommy_grip_m2[] = {
    0x8006, 0x8002, 0x8009, 0x8002, 0x8007, 0x8009, 0x8006, 0x8005, 0x8002, 0x8005, 0x8001, 0x8002,
    0x8005, 0x8004, 0x8001, 0x8004, 0x8000, 0x8001, 0x8004, 0x8003, 0x8000, 0x8003, 0x8008, 0x8000,
    0x801F, 0x801E, 0x8013, 0x801E, 0x801D, 0x8013, 0x801D, 0x8015, 0x8013, 0x8015, 0x8014, 0x8013,
    0x801D, 0x801C, 0x8015, 0x801C, 0x8016, 0x8015, 0x801C, 0x801B, 0x8016, 0x801B, 0x8017, 0x8016,
    0x801B, 0x800C, 0x8017, 0x800C, 0x800A, 0x8017, 0x800A, 0x8019, 0x8017, 0x8019, 0x8018, 0x8017,
    0x800A, 0x800B, 0x8019, 0x800B, 0x801A, 0x8019, 0x800B, 0x800D, 0x801A, 0x800D, 0x8012, 0x801A,
    0x800D, 0x800E, 0x8012, 0x800E, 0x8011, 0x8012, 0x800E, 0x800F, 0x8011, 0x800F, 0x8010, 0x8011,
};
static const uint16_t k_ts2_tommy_grip_m3[] = {   /* material 3 run */
    303, 240, 272,  240, 238, 272,  303, 334, 240,  334, 330, 240,
    330, 262, 240,  262, 268, 240,  330, 323, 262,  323, 256, 262,
    323, 318, 256,  318, 246, 256,  318, 308, 246,  308, 277, 246,
};
/* Soviet S47 (ak47_ph.xbr): the bottom of the pistol grip (16 edges) and the
 * receiver's underside (7). */
static const uint16_t k_ts2_s47_grip_m4[] = {   /* material 4 run */
    914, 921, 902,  921, 929, 902,  929, 896, 902,  914, 920, 921,
    914, 913, 920,  913, 922, 920,  913, 911, 922,  911, 924, 922,
    911, 908, 924,  908, 926, 924,  908, 907, 926,  907, 927, 926,
    907, 1150, 927,  1150, 919, 927,
};
static const uint16_t k_ts2_s47_grip_m2[] = {   /* material 2 run */
    740, 729, 735,  729, 623, 735,  623, 616, 735,  616, 655, 735,
    655, 657, 735,
};
/* SBP90 (uzi_ph.xbr): the underside of the stock, behind and under the thumb
 * hole (12 edges), and the bottom of the front grip (12). */
static const uint16_t k_ts2_sbp90_grip_m1[] = {   /* material 1 run */
    798, 809, 800,  809, 811, 800,  798, 796, 809,  796, 802, 809,
};
static const uint16_t k_ts2_sbp90_grip_m5[] = {   /* material 5 run */
    238, 243, 339,  243, 579, 339,  243, 245, 579,  245, 577, 579,
    245, 247, 577,  247, 406, 577,  164, 306, 97,  306, 312, 97,
    312, 318, 97,  318, 401, 97,  164, 181, 306,  181, 300, 306,
    181, 192, 300,  192, 288, 300,  192, 202, 288,  202, 419, 288,
};
/* Tactical 12-Gauge (assaultshotgun_ph.xbr): the bottom of the grip (6 edges),
 * the patch in front of it (12) and the receiver's underside forward to the
 * fore-end (32). */
static const uint16_t k_ts2_t12_grip_m2[] = {   /* material 2 run */
    776, 697, 691,  776, 763, 697,  763, 720, 697,  763, 760, 720,
};
static const uint16_t k_ts2_t12_grip_m5[] = {   /* material 5 run */
    485, 487, 483,  487, 489, 483,  489, 491, 483,  491, 493, 483,
    493, 495, 483,  495, 497, 483,  497, 499, 483,  499, 477, 483,
    477, 479, 483,  479, 481, 483,  583, 324, 581,  324, 578, 581,
    324, 193, 578,  193, 61, 578,  61, 741, 578,  61, 62, 741,
    324, 153, 193,  153, 165, 193,  165, 174, 193,  174, 175, 193,
    175, 211, 193,  211, 209, 193,  175, 216, 211,  216, 212, 211,
    175, 177, 216,  177, 179, 216,  179, 137, 216,  137, 100, 216,
    100, 99, 216,  99, 21, 216,  21, 219, 216,  219, 201, 216,
    324, 299, 153,  299, 251, 153,  251, 593, 153,  593, 155, 153,
    593, 587, 155,  587, 157, 155,  587, 706, 157,  706, 102, 157,
};
/* Lasergun (laser_ph.xbr): the underside of the grip section (17 edges). */
static const uint16_t k_ts2_laser_grip_m6[] = {   /* material 6 run */
    265, 286, 264,  286, 248, 264,  248, 246, 264,  246, 254, 264,
    246, 240, 254,  240, 256, 254,  240, 242, 256,  242, 258, 256,
    242, 243, 258,  243, 396, 258,  265, 236, 286,  236, 284, 286,
    236, 278, 284,  278, 282, 284,  278, 280, 282,
};
/* Minigun (minigun_ph.xbr): its curved handle (piece 2) is a single-sided
 * plate, seen through from below and from the right; its own 24 triangles
 * drawn the other way round give it a back. Piece 3, section 1 (the
 * handle's second pass) has the same face list, so it gets the same. The
 * list is a plain strip of quads that also sits inside longer lists of the
 * Lasergun and the Vintage Rifle, so it is matched only as a whole draw. */
static const uint16_t k_ts2_minigun_handle_back[] = {   /* piece 2, material 4 run */
    18, 20, 19,  20, 21, 19,  20, 22, 21,  22, 23, 21,
    22, 24, 23,  24, 25, 23,  19, 17, 18,  17, 16, 18,
    17, 15, 16,  15, 14, 16,  15, 13, 14,  13, 12, 14,
    13, 11, 12,  11, 10, 12,  11, 9, 10,  9, 8, 10,
    9, 7, 8,  7, 6, 8,  7, 5, 6,  5, 4, 6,
    5, 3, 4,  3, 2, 4,  3, 1, 2,  1, 0, 2,
};

/* Temporal Uplink (mapboy_ph.xbr): the case is open wherever the flat game
 * never looked. Held up in VR one sees behind, above and under it: the
 * screen panel is a tray with no back and no top, the top of its front part
 * is missing, and under the base one looks up into the keypads' wells at
 * the backs of the keys. Flat panels close it, each over the case's own rim
 * on vertices of their own (xbox_vr_add_gun_mesh), keyed by piece 0's run
 * of material 3 and so drawn in its texture: the dark casing of the sides
 * (texture 1619), with texture coordinates by position over the texture's
 * upper part. The panel's back, the chamfer above it and its top behind the
 * screen share one bent rim of eight corners and are three flat panels (the
 * least-area cover of that rim would cut the corner off); the others are the
 * top of the front part, the two wells and the arch under the base, and the
 * strip behind the hinge. Nothing seen from the player's side changes; the
 * screen (piece 2), the knob (3), the keypads (1) and the small quad under
 * the screen (4) are left as they are. */
static const XboxVrGunVertex k_ts2_uplink_back_v[] = {   /* piece 0: panels over its open rims */
    { 318, { 0.09766f, 0.01758f, 0.05273f }, { 0.0800f, 0.0800f } },
    { 348, { -0.10938f, 0.01758f, -0.00293f }, { 0.9200f, 0.0805f } },
    { 358, { -0.11719f, 0.17676f, 0.02832f }, { 0.9171f, 0.4500f } },
    { 316, { 0.08887f, 0.17676f, 0.08398f }, { 0.0808f, 0.4496f } },
    { 316, { 0.08887f, 0.17676f, 0.08398f }, { 0.0807f, 0.0800f } },
    { 358, { -0.11719f, 0.17676f, 0.02832f }, { 0.9180f, 0.0974f } },
    { 356, { -0.11719f, 0.18164f, 0.02637f }, { 0.9200f, 0.4322f } },
    { 332, { 0.08984f, 0.18164f, 0.08106f }, { 0.0800f, 0.4500f } },
    { 332, { 0.08984f, 0.18164f, 0.08106f }, { 0.0821f, 0.0800f } },
    { 356, { -0.11719f, 0.18164f, 0.02637f }, { 0.9200f, 0.0809f } },
    { 328, { -0.10840f, 0.18750f, -0.00488f }, { 0.9179f, 0.4500f } },
    { 329, { 0.09863f, 0.18750f, 0.04981f }, { 0.0800f, 0.4491f } },
    { 585, { 0.10742f, 0.17871f, -0.00293f }, { 0.0895f, 0.4213f } },
    { 587, { 0.09766f, 0.18750f, -0.00293f }, { 0.1270f, 0.4421f } },
    { 589, { 0.08496f, 0.19043f, -0.00586f }, { 0.1780f, 0.4490f } },
    { 591, { -0.06934f, 0.19043f, -0.04785f }, { 0.8040f, 0.4500f } },
    { 602, { 0.10352f, 0.02930f, 0.02148f }, { 0.0932f, 0.0800f } },
    { 607, { -0.09375f, 0.02930f, -0.03125f }, { 0.8928f, 0.0814f } },
    { 615, { -0.08398f, 0.17969f, 0.00586f }, { 0.8241f, 0.4345f } },
    { 617, { -0.09570f, 0.17676f, 0.00195f }, { 0.8723f, 0.4277f } },
    { 619, { -0.10449f, 0.16797f, -0.00293f }, { 0.9099f, 0.4071f } },
    { 621, { -0.10644f, 0.15430f, -0.00586f }, { 0.9200f, 0.3751f } },
    { 624, { 0.11035f, 0.16602f, -0.00488f }, { 0.0800f, 0.3915f } },
    { 625, { 0.09668f, 0.15430f, 0.04883f }, { 0.0964f, 0.3737f } },
    { 656, { -0.09961f, 0.02930f, -0.03223f }, { 0.9162f, 0.0815f } },
    { 660, { 0.09766f, 0.02930f, 0.02051f }, { 0.1166f, 0.0801f } },
    { 662, { 0.09082f, 0.15430f, 0.04688f }, { 0.1204f, 0.3737f } },
    { 664, { 0.08789f, 0.16504f, 0.04883f }, { 0.1300f, 0.3990f } },
    { 666, { 0.08106f, 0.17090f, 0.04785f }, { 0.1569f, 0.4127f } },
    { 668, { 0.07031f, 0.17383f, 0.04590f }, { 0.1997f, 0.4197f } },
    { 670, { -0.08301f, 0.17383f, 0.00488f }, { 0.8212f, 0.4208f } },
    { 672, { -0.09277f, 0.17090f, 0.00098f }, { 0.8618f, 0.4139f } },
    { 674, { -0.09961f, 0.16504f, -0.00195f }, { 0.8905f, 0.4002f } },
    { 676, { -0.10059f, 0.15430f, -0.00488f }, { 0.8967f, 0.3749f } },
    { 366, { -0.03320f, -0.00879f, -0.00488f }, { 0.0800f, 0.4500f } },
    { 368, { -0.02441f, -0.04297f, -0.03809f }, { 0.0829f, 0.0800f } },
    { 385, { -0.10352f, -0.00879f, -0.02441f }, { 0.9200f, 0.4481f } },
    { 392, { -0.09473f, -0.04297f, -0.05664f }, { 0.9199f, 0.0832f } },
    { 248, { 0.10449f, -0.00879f, 0.03125f }, { 0.0856f, 0.4500f } },
    { 250, { 0.11328f, -0.04297f, -0.00098f }, { 0.0800f, 0.0824f } },
    { 267, { 0.03418f, -0.00879f, 0.01269f }, { 0.9200f, 0.4475f } },
    { 274, { 0.04297f, -0.04297f, -0.01953f }, { 0.9144f, 0.0800f } },
    { 110, { 0.02148f, -0.02539f, 0.01660f }, { 0.6962f, 0.4292f } },
    { 112, { 0.01465f, -0.01953f, 0.02051f }, { 0.8069f, 0.3905f } },
    { 114, { 0.00488f, -0.01465f, 0.02246f }, { 0.8958f, 0.3298f } },
    { 116, { -0.00586f, -0.01367f, 0.02148f }, { 0.9200f, 0.2584f } },
    { 118, { -0.01562f, -0.01465f, 0.01758f }, { 0.8946f, 0.1888f } },
    { 120, { -0.02344f, -0.01953f, 0.01074f }, { 0.7981f, 0.1276f } },
    { 122, { -0.02734f, -0.02539f, 0.00293f }, { 0.6738f, 0.0902f } },
    { 124, { -0.02734f, -0.03320f, -0.00391f }, { 0.5309f, 0.0800f } },
    { 126, { 0.02539f, -0.03320f, 0.00977f }, { 0.5446f, 0.4443f } },
    { 128, { 0.03125f, -0.05566f, -0.01172f }, { 0.1031f, 0.4500f } },
    { 138, { 0.00488f, -0.05566f, -0.01953f }, { 0.0868f, 0.2663f } },
    { 140, { -0.02148f, -0.05566f, -0.02637f }, { 0.0800f, 0.0841f } },
    { 0, { 0.10547f, 0.00195f, 0.05566f }, { 0.0800f, 0.0800f } },
    { 29, { -0.11816f, 0.01758f, -0.00684f }, { 0.9184f, 0.4500f } },
    { 75, { -0.11914f, 0.00195f, -0.00488f }, { 0.9200f, 0.0804f } },
    { 76, { -0.11914f, 0.00977f, -0.00391f }, { 0.9191f, 0.2591f } },
    { 78, { 0.10547f, 0.01758f, 0.05371f }, { 0.0818f, 0.4488f } },
    { 80, { 0.10449f, 0.00977f, 0.05566f }, { 0.0834f, 0.2608f } },
};
static const uint16_t k_ts2_uplink_back[] = {
    0x8000, 0x8002, 0x8001, 0x8000, 0x8003, 0x8002, 0x8004, 0x8006, 0x8005, 0x8004, 0x8007, 0x8006,
    0x8008, 0x800A, 0x8009, 0x8008, 0x800B, 0x800A, 0x8017, 0x8010, 0x8019, 0x8017, 0x8019, 0x801A,
    0x8017, 0x801A, 0x801B, 0x8017, 0x8016, 0x801B, 0x8016, 0x800C, 0x801B, 0x800C, 0x800D, 0x801B,
    0x800D, 0x801C, 0x801B, 0x800D, 0x800E, 0x801C, 0x800E, 0x801D, 0x801C, 0x800E, 0x800F, 0x801D,
    0x800F, 0x801E, 0x801D, 0x800F, 0x8012, 0x801E, 0x8012, 0x801E, 0x8013, 0x8013, 0x801E, 0x801F,
    0x8013, 0x801F, 0x8020, 0x8013, 0x8020, 0x8014, 0x8014, 0x8015, 0x8020, 0x8015, 0x8020, 0x8021,
    0x8015, 0x8021, 0x8018, 0x8018, 0x8021, 0x8011, 0x8022, 0x8024, 0x8023, 0x8024, 0x8025, 0x8023,
    0x8026, 0x8029, 0x8027, 0x8026, 0x8028, 0x8029, 0x8032, 0x8034, 0x8033, 0x8032, 0x8031, 0x8034,
    0x8031, 0x8035, 0x8034, 0x8032, 0x802B, 0x8031, 0x802B, 0x802D, 0x8031, 0x802D, 0x802F, 0x8031,
    0x802F, 0x8030, 0x8031, 0x802D, 0x802E, 0x802F, 0x802B, 0x802C, 0x802D, 0x8032, 0x802A, 0x802B,
    0x8039, 0x8038, 0x8037, 0x8038, 0x803A, 0x8037, 0x8038, 0x8036, 0x803A, 0x8036, 0x803A, 0x803B,
};

/* VR: barrels. A held gun's barrel is modelled by its outside alone, as the
 * flat game only ever showed it from behind: turned toward the face in VR,
 * one looks straight down it. Each barrel below gets a bore, drawn black
 * (XBOX_VR_GUN_FACES_DARK) so it reads as a hole: a tube of its own
 * vertices (xbox_vr_add_gun_mesh), the wall's own set in toward the axis by
 * 8% of the muzzle's radius, with a lip from the muzzle's rim down to it
 * and a bottom: over the rim of the bore's inner end (the same tube's rim
 * inside the gun), or, where the model has no inner end, one radius in.
 * Set in, the tube never lies in the wall's own plane: drawn in place (the
 * wall's triangles wound the other way) it showed black on the outside of
 * the barrel in the headset, where the gun is drawn with both sides of its
 * faces. Where a muzzle's end face (the ring between the bore and the
 * outside of the barrel) is missing, it is filled in the barrel's own
 * texture; a magazine tube under a barrel gets a cap in its own metal, not
 * a bore. Each entry's key is a listed run of its own section (for the
 * bores, its longest), checked against every listed run of all 30 held
 * guns. Picked by hand, gun by gun, from pictures of each muzzle. The
 * Grenade Launcher, the Rocket Launcher, the Homing Launcher and the
 * ElectroTool are left as they are. */
/* Tommy Gun: the barrel, from the muzzle to its inner end 364 mm in. */
static const XboxVrGunVertex k_ts2_tommy_bore_p0s0_v[] = {   /* black: piece 0 section 0 */
    { 1310, { 0.01259f, 0.04677f, 0.71621f }, { 0.0066f, 0.4999f } },
    { 1308, { 0.00629f, 0.05052f, 0.71621f }, { 0.0066f, 0.6240f } },
    { 1312, { 0.01634f, 0.04047f, 0.71621f }, { 0.0066f, 0.3759f } },
    { 1314, { 0.01761f, 0.03418f, 0.71621f }, { 0.0066f, 0.2518f } },
    { 1316, { 0.01634f, 0.02789f, 0.71621f }, { 0.0066f, 0.1278f } },
    { 1318, { 0.01259f, 0.02159f, 0.71621f }, { 0.0066f, 0.0037f } },
    { 1320, { 0.00629f, 0.01784f, 0.71621f }, { 0.0066f, -0.1203f } },
    { 1290, { 0.00000f, 0.01657f, 0.71621f }, { 0.0066f, 1.7404f } },
    { 1292, { -0.00629f, 0.01784f, 0.71621f }, { 0.0066f, 1.6163f } },
    { 1294, { -0.01259f, 0.02159f, 0.71621f }, { 0.0066f, 1.4923f } },
    { 1296, { -0.01634f, 0.02789f, 0.71621f }, { 0.0066f, 1.3682f } },
    { 1298, { -0.01761f, 0.03418f, 0.71621f }, { 0.0066f, 1.2442f } },
    { 1300, { -0.01634f, 0.04047f, 0.71621f }, { 0.0066f, 1.1202f } },
    { 1302, { -0.01259f, 0.04677f, 0.71621f }, { 0.0066f, 0.9961f } },
    { 1304, { -0.00629f, 0.05052f, 0.71621f }, { 0.0066f, 0.8721f } },
    { 1306, { 0.00000f, 0.05179f, 0.71621f }, { 0.0066f, 0.7480f } },
    { 950, { 0.00495f, 0.04778f, 0.53457f }, { -6.4934f, 0.6240f } },
    { 951, { 0.00760f, 0.05191f, 0.35273f }, { 7.8281f, 0.6240f } },
    { 952, { 0.00985f, 0.04403f, 0.53457f }, { -6.4934f, 0.4999f } },
    { 953, { 0.01396f, 0.04814f, 0.35273f }, { 7.8281f, 0.4999f } },
    { 954, { 0.01365f, 0.04038f, 0.53457f }, { -6.4934f, 0.3759f } },
    { 955, { 0.01773f, 0.04178f, 0.35273f }, { 7.8281f, 0.3759f } },
    { 956, { 0.01487f, 0.03418f, 0.53457f }, { -6.4934f, 0.2518f } },
    { 957, { 0.01898f, 0.03418f, 0.35273f }, { 7.8281f, 0.2518f } },
    { 958, { 0.01360f, 0.02923f, 0.53457f }, { -6.4934f, 0.1278f } },
    { 959, { 0.01773f, 0.02658f, 0.35273f }, { 7.8281f, 0.1278f } },
    { 960, { 0.00985f, 0.02432f, 0.53457f }, { -6.4934f, 0.0037f } },
    { 961, { 0.01396f, 0.02022f, 0.35273f }, { 7.8281f, 0.0037f } },
    { 962, { 0.00495f, 0.02058f, 0.53457f }, { -6.4934f, -0.1203f } },
    { 963, { 0.00760f, 0.01645f, 0.35273f }, { 7.8281f, -0.1203f } },
    { 964, { 0.00000f, 0.01930f, 0.53457f }, { -6.4934f, -0.2443f } },
    { 965, { 0.00000f, 0.01520f, 0.35273f }, { 7.8281f, -0.2443f } },
    { 949, { 0.00000f, 0.05316f, 0.35273f }, { 7.8281f, 0.7480f } },
    { 948, { 0.00000f, 0.04905f, 0.53457f }, { -6.4934f, 0.7480f } },
    { 947, { -0.00760f, 0.05191f, 0.35273f }, { 7.8281f, 0.8721f } },
    { 946, { -0.00495f, 0.04778f, 0.53457f }, { -6.4934f, 0.8721f } },
    { 945, { -0.01396f, 0.04814f, 0.35273f }, { 7.8281f, 0.9961f } },
    { 944, { -0.00985f, 0.04403f, 0.53457f }, { -6.4934f, 0.9961f } },
    { 943, { -0.01773f, 0.04178f, 0.35273f }, { 7.8281f, 1.1202f } },
    { 942, { -0.01365f, 0.04038f, 0.53457f }, { -6.4934f, 1.1202f } },
    { 941, { -0.01898f, 0.03418f, 0.35273f }, { 7.8281f, 1.2442f } },
    { 940, { -0.01487f, 0.03418f, 0.53457f }, { -6.4934f, 1.2442f } },
    { 939, { -0.01773f, 0.02658f, 0.35273f }, { 7.8281f, 1.3682f } },
    { 938, { -0.01360f, 0.02923f, 0.53457f }, { -6.4934f, 1.3682f } },
    { 937, { -0.01396f, 0.02022f, 0.35273f }, { 7.8281f, 1.4923f } },
    { 936, { -0.00985f, 0.02432f, 0.53457f }, { -6.4934f, 1.4923f } },
    { 935, { -0.00760f, 0.01645f, 0.35273f }, { 7.8281f, 1.6163f } },
    { 934, { -0.00495f, 0.02058f, 0.53457f }, { -6.4934f, 1.6163f } },
    { 1274, { 0.00495f, 0.04778f, 0.70820f }, { 0.0066f, 0.6240f } },
    { 1276, { 0.00985f, 0.04403f, 0.70820f }, { 0.0066f, 0.4999f } },
    { 1278, { 0.01365f, 0.04038f, 0.70820f }, { 0.0066f, 0.3759f } },
    { 1280, { 0.01487f, 0.03418f, 0.70820f }, { 0.0066f, 0.2518f } },
    { 1282, { 0.01360f, 0.02923f, 0.70820f }, { 0.0066f, 0.1278f } },
    { 1284, { 0.00985f, 0.02432f, 0.70820f }, { 0.0066f, 0.0037f } },
    { 1286, { 0.00495f, 0.02058f, 0.70820f }, { 0.0066f, -0.1203f } },
    { 1288, { 0.00000f, 0.01930f, 0.70820f }, { 0.0066f, -0.2443f } },
    { 1272, { 0.00000f, 0.04905f, 0.70820f }, { 0.0066f, 0.7480f } },
    { 1270, { -0.00495f, 0.04778f, 0.70820f }, { 0.0066f, 0.8721f } },
    { 1268, { -0.00985f, 0.04403f, 0.70820f }, { 0.0066f, 0.9961f } },
    { 1266, { -0.01365f, 0.04038f, 0.70820f }, { 0.0066f, 1.1202f } },
    { 1264, { -0.01487f, 0.03418f, 0.70820f }, { 0.0066f, 1.2442f } },
    { 1262, { -0.01360f, 0.02923f, 0.70820f }, { 0.0066f, 1.3682f } },
    { 1260, { -0.00985f, 0.02432f, 0.70820f }, { 0.0066f, 1.4923f } },
    { 1258, { -0.00495f, 0.02058f, 0.70820f }, { 0.0066f, 1.6163f } },
    { 1309, { 0.00629f, 0.05052f, 0.63711f }, { 1.0298f, 0.6240f } },
    { 1311, { 0.01259f, 0.04677f, 0.63711f }, { 1.0298f, 0.4999f } },
    { 1313, { 0.01634f, 0.04047f, 0.63711f }, { 1.0298f, 0.3759f } },
    { 1315, { 0.01761f, 0.03418f, 0.63711f }, { 1.0298f, 0.2518f } },
    { 1317, { 0.01634f, 0.02789f, 0.63711f }, { 1.0298f, 0.1278f } },
    { 1319, { 0.01259f, 0.02159f, 0.63711f }, { 1.0298f, 0.0037f } },
    { 1321, { 0.00629f, 0.01784f, 0.63711f }, { 1.0298f, -0.1203f } },
    { 1323, { 0.00000f, 0.01657f, 0.63711f }, { 1.0298f, -0.2443f } },
    { 1307, { 0.00000f, 0.05179f, 0.63711f }, { 1.0298f, 0.7480f } },
    { 1305, { -0.00629f, 0.05052f, 0.63711f }, { 1.0298f, 0.8721f } },
    { 1303, { -0.01259f, 0.04677f, 0.63711f }, { 1.0298f, 0.9961f } },
    { 1301, { -0.01634f, 0.04047f, 0.63711f }, { 1.0298f, 1.1202f } },
    { 1299, { -0.01761f, 0.03418f, 0.63711f }, { 1.0298f, 1.2442f } },
    { 1297, { -0.01634f, 0.02789f, 0.63711f }, { 1.0298f, 1.3682f } },
    { 1295, { -0.01259f, 0.02159f, 0.63711f }, { 1.0298f, 1.4923f } },
    { 1293, { -0.00629f, 0.01784f, 0.63711f }, { 1.0298f, 1.6163f } },
};
static const uint16_t k_ts2_tommy_bore_p0s0[] = {
    1308, 0x8000, 1310, 1308, 0x8001, 0x8000, 1310, 0x8002, 1312, 1310, 0x8000, 0x8002,
    1312, 0x8003, 1314, 1312, 0x8002, 0x8003, 1314, 0x8004, 1316, 1314, 0x8003, 0x8004,
    1316, 0x8005, 1318, 1316, 0x8004, 0x8005, 1318, 0x8006, 1320, 1318, 0x8005, 0x8006,
    1320, 0x8007, 1290, 1320, 0x8006, 0x8007, 1290, 0x8008, 1292, 1290, 0x8007, 0x8008,
    1292, 0x8009, 1294, 1292, 0x8008, 0x8009, 1294, 0x800A, 1296, 1294, 0x8009, 0x800A,
    1296, 0x800B, 1298, 1296, 0x800A, 0x800B, 1298, 0x800C, 1300, 1298, 0x800B, 0x800C,
    1300, 0x800D, 1302, 1300, 0x800C, 0x800D, 1302, 0x800E, 1304, 1302, 0x800D, 0x800E,
    1304, 0x800F, 1306, 1304, 0x800E, 0x800F, 1306, 0x8001, 1308, 1306, 0x800F, 0x8001,
    0x8010, 0x8011, 0x8012, 0x8011, 0x8013, 0x8012, 0x8013, 0x8014, 0x8012, 0x8013, 0x8015, 0x8014,
    0x8015, 0x8016, 0x8014, 0x8015, 0x8017, 0x8016, 0x8017, 0x8018, 0x8016, 0x8017, 0x8019, 0x8018,
    0x8019, 0x801A, 0x8018, 0x8019, 0x801B, 0x801A, 0x801B, 0x801C, 0x801A, 0x801B, 0x801D, 0x801C,
    0x801D, 0x801E, 0x801C, 0x801D, 0x801F, 0x801E, 0x8010, 0x8020, 0x8011, 0x8010, 0x8021, 0x8020,
    0x8021, 0x8022, 0x8020, 0x8021, 0x8023, 0x8022, 0x8023, 0x8024, 0x8022, 0x8023, 0x8025, 0x8024,
    0x8025, 0x8026, 0x8024, 0x8025, 0x8027, 0x8026, 0x8027, 0x8028, 0x8026, 0x8027, 0x8029, 0x8028,
    0x8029, 0x802A, 0x8028, 0x8029, 0x802B, 0x802A, 0x802B, 0x802C, 0x802A, 0x802B, 0x802D, 0x802C,
    0x802D, 0x802E, 0x802C, 0x802D, 0x802F, 0x802E, 0x802F, 0x801F, 0x802E, 0x802F, 0x801E, 0x801F,
    0x8030, 0x8010, 0x8031, 0x8010, 0x8012, 0x8031, 0x8012, 0x8032, 0x8031, 0x8012, 0x8014, 0x8032,
    0x8014, 0x8033, 0x8032, 0x8014, 0x8016, 0x8033, 0x8016, 0x8034, 0x8033, 0x8016, 0x8018, 0x8034,
    0x8018, 0x8035, 0x8034, 0x8018, 0x801A, 0x8035, 0x801A, 0x8036, 0x8035, 0x801A, 0x801C, 0x8036,
    0x801C, 0x8037, 0x8036, 0x801C, 0x801E, 0x8037, 0x8030, 0x8021, 0x8010, 0x8030, 0x8038, 0x8021,
    0x8038, 0x8023, 0x8021, 0x8038, 0x8039, 0x8023, 0x8039, 0x8025, 0x8023, 0x8039, 0x803A, 0x8025,
    0x803A, 0x8027, 0x8025, 0x803A, 0x803B, 0x8027, 0x803B, 0x8029, 0x8027, 0x803B, 0x803C, 0x8029,
    0x803C, 0x802B, 0x8029, 0x803C, 0x803D, 0x802B, 0x803D, 0x802D, 0x802B, 0x803D, 0x803E, 0x802D,
    0x803E, 0x802F, 0x802D, 0x803E, 0x803F, 0x802F, 0x803F, 0x801E, 0x802F, 0x803F, 0x8037, 0x801E,
    0x8001, 0x8040, 0x8000, 0x8040, 0x8041, 0x8000, 0x8041, 0x8002, 0x8000, 0x8041, 0x8042, 0x8002,
    0x8042, 0x8003, 0x8002, 0x8042, 0x8043, 0x8003, 0x8043, 0x8004, 0x8003, 0x8043, 0x8044, 0x8004,
    0x8044, 0x8005, 0x8004, 0x8044, 0x8045, 0x8005, 0x8045, 0x8006, 0x8005, 0x8045, 0x8046, 0x8006,
    0x8046, 0x8007, 0x8006, 0x8046, 0x8047, 0x8007, 0x8001, 0x8048, 0x8040, 0x8001, 0x800F, 0x8048,
    0x800F, 0x8049, 0x8048, 0x800F, 0x800E, 0x8049, 0x800E, 0x804A, 0x8049, 0x800E, 0x800D, 0x804A,
    0x800D, 0x804B, 0x804A, 0x800D, 0x800C, 0x804B, 0x800C, 0x804C, 0x804B, 0x800C, 0x800B, 0x804C,
    0x800B, 0x804D, 0x804C, 0x800B, 0x800A, 0x804D, 0x800A, 0x804E, 0x804D, 0x800A, 0x8009, 0x804E,
    0x8009, 0x804F, 0x804E, 0x8009, 0x8008, 0x804F, 0x8008, 0x8047, 0x804F, 0x8008, 0x8007, 0x8047,
    0x8015, 0x8013, 0x8017, 0x8017, 0x8013, 0x8019, 0x8019, 0x8013, 0x801B, 0x801B, 0x8013, 0x801D,
    0x801D, 0x8013, 0x801F, 0x801F, 0x8013, 0x802E, 0x802E, 0x8013, 0x802C, 0x802C, 0x8013, 0x802A,
    0x802A, 0x8013, 0x8028, 0x8028, 0x8013, 0x8026, 0x8026, 0x8013, 0x8024, 0x8024, 0x8013, 0x8022,
    0x8022, 0x8013, 0x8020, 0x8020, 0x8013, 0x8011,
};
/* Minigun: its six barrels, each to its far end, and the inside of the shroud
 * round them with a back plate behind the barrels. */
static const XboxVrGunVertex k_ts2_minigun_bore_p0s0_v[] = {   /* black: piece 0 section 0 */
    { 542, { -0.09794f, 0.19250f, 1.14248f }, { 0.3106f, 0.1162f } },
    { 540, { -0.08535f, 0.15566f, 1.14248f }, { 0.3106f, 0.2461f } },
    { 544, { -0.09522f, 0.23023f, 1.14248f }, { 0.3106f, 0.0459f } },
    { 546, { -0.07817f, 0.26528f, 1.14248f }, { 0.3106f, 0.0459f } },
    { 548, { -0.04941f, 0.29043f, 1.14248f }, { 0.3106f, 0.1162f } },
    { 550, { -0.01258f, 0.30302f, 1.14248f }, { 0.3106f, 0.2461f } },
    { 552, { 0.02515f, 0.30030f, 1.14248f }, { 0.3106f, 0.4158f } },
    { 554, { 0.06020f, 0.28324f, 1.14248f }, { 0.3106f, 0.5995f } },
    { 556, { 0.08535f, 0.25449f, 1.14248f }, { 0.3106f, 0.7692f } },
    { 526, { 0.09794f, 0.21766f, 1.14248f }, { 0.3106f, 0.8991f } },
    { 528, { 0.09522f, 0.17992f, 1.14248f }, { 0.3106f, 0.9694f } },
    { 530, { 0.07817f, 0.14488f, 1.14248f }, { 0.3106f, 0.9694f } },
    { 532, { 0.04941f, 0.11973f, 1.14248f }, { 0.3106f, 0.8991f } },
    { 534, { 0.01258f, 0.10714f, 1.14248f }, { 0.3106f, 0.7692f } },
    { 536, { -0.02515f, 0.10985f, 1.14248f }, { 0.3106f, 0.5995f } },
    { 538, { -0.06020f, 0.12691f, 1.14248f }, { 0.3106f, 0.4158f } },
    { 541, { -0.08535f, 0.15566f, 1.13086f }, { 0.5729f, 0.2461f } },
    { 539, { -0.06020f, 0.12691f, 1.13086f }, { 0.5729f, 0.4158f } },
    { 537, { -0.02515f, 0.10985f, 1.13086f }, { 0.5729f, 0.5995f } },
    { 535, { 0.01258f, 0.10714f, 1.13086f }, { 0.5729f, 0.7692f } },
    { 533, { 0.04941f, 0.11973f, 1.13086f }, { 0.5729f, 0.8991f } },
    { 531, { 0.07817f, 0.14488f, 1.13086f }, { 0.5729f, 0.9694f } },
    { 529, { 0.09522f, 0.17992f, 1.13086f }, { 0.5729f, 0.9694f } },
    { 527, { 0.09794f, 0.21766f, 1.13086f }, { 0.5729f, 0.8991f } },
    { 543, { -0.09794f, 0.19250f, 1.13086f }, { 0.5729f, 0.1162f } },
    { 545, { -0.09522f, 0.23023f, 1.13086f }, { 0.5729f, 0.0459f } },
    { 547, { -0.07817f, 0.26528f, 1.13086f }, { 0.5729f, 0.0459f } },
    { 549, { -0.04941f, 0.29043f, 1.13086f }, { 0.5729f, 0.1162f } },
    { 551, { -0.01258f, 0.30302f, 1.13086f }, { 0.5729f, 0.2461f } },
    { 553, { 0.02515f, 0.30030f, 1.13086f }, { 0.5729f, 0.4158f } },
    { 555, { 0.06020f, 0.28324f, 1.13086f }, { 0.5729f, 0.5995f } },
    { 557, { 0.08535f, 0.25449f, 1.13086f }, { 0.5729f, 0.7692f } },
    { 576, { -0.09794f, 0.19250f, 1.07031f }, { 0.3106f, 0.1162f } },
    { 574, { -0.08535f, 0.15566f, 1.07031f }, { 0.3106f, 0.2461f } },
    { 575, { -0.08535f, 0.15566f, 1.05762f }, { 0.5729f, 0.2461f } },
    { 573, { -0.06020f, 0.12691f, 1.05762f }, { 0.5729f, 0.4158f } },
    { 572, { -0.06020f, 0.12691f, 1.07031f }, { 0.3106f, 0.4158f } },
    { 571, { -0.02515f, 0.10985f, 1.05762f }, { 0.5729f, 0.5995f } },
    { 570, { -0.02515f, 0.10985f, 1.07031f }, { 0.3106f, 0.5995f } },
    { 569, { 0.01258f, 0.10714f, 1.05762f }, { 0.5729f, 0.7692f } },
    { 568, { 0.01258f, 0.10714f, 1.07031f }, { 0.3106f, 0.7692f } },
    { 567, { 0.04941f, 0.11973f, 1.05762f }, { 0.5729f, 0.8991f } },
    { 566, { 0.04941f, 0.11973f, 1.07031f }, { 0.3106f, 0.8991f } },
    { 565, { 0.07817f, 0.14488f, 1.05762f }, { 0.5729f, 0.9694f } },
    { 564, { 0.07817f, 0.14488f, 1.07031f }, { 0.3106f, 0.9694f } },
    { 563, { 0.09522f, 0.17992f, 1.05762f }, { 0.5729f, 0.9694f } },
    { 562, { 0.09522f, 0.17992f, 1.07031f }, { 0.3106f, 0.9694f } },
    { 561, { 0.09794f, 0.21766f, 1.05762f }, { 0.5729f, 0.8991f } },
    { 577, { -0.09794f, 0.19250f, 1.05762f }, { 0.5729f, 0.1162f } },
    { 578, { -0.09522f, 0.23023f, 1.07031f }, { 0.3106f, 0.0459f } },
    { 579, { -0.09522f, 0.23023f, 1.05762f }, { 0.5729f, 0.0459f } },
    { 580, { -0.07817f, 0.26528f, 1.07031f }, { 0.3106f, 0.0459f } },
    { 581, { -0.07817f, 0.26528f, 1.05762f }, { 0.5729f, 0.0459f } },
    { 582, { -0.04941f, 0.29043f, 1.07031f }, { 0.3106f, 0.1162f } },
    { 583, { -0.04941f, 0.29043f, 1.05762f }, { 0.5729f, 0.1162f } },
    { 584, { -0.01258f, 0.30302f, 1.07031f }, { 0.3106f, 0.2461f } },
    { 585, { -0.01258f, 0.30302f, 1.05762f }, { 0.5729f, 0.2461f } },
    { 586, { 0.02515f, 0.30030f, 1.07031f }, { 0.3106f, 0.4158f } },
    { 587, { 0.02515f, 0.30030f, 1.05762f }, { 0.5729f, 0.4158f } },
    { 588, { 0.06020f, 0.28324f, 1.07031f }, { 0.3106f, 0.5995f } },
    { 589, { 0.06020f, 0.28324f, 1.05762f }, { 0.5729f, 0.5995f } },
    { 590, { 0.08535f, 0.25449f, 1.07031f }, { 0.3106f, 0.7692f } },
    { 591, { 0.08535f, 0.25449f, 1.05762f }, { 0.5729f, 0.7692f } },
    { 560, { 0.09794f, 0.21766f, 1.07031f }, { 0.3106f, 0.8991f } },
    { 504, { -0.06020f, 0.12691f, 0.73633f }, { 0.3106f, 0.4158f } },
    { 502, { -0.02515f, 0.10985f, 0.73633f }, { 0.3106f, 0.5995f } },
    { 506, { -0.08535f, 0.15566f, 0.73633f }, { 0.3106f, 0.2461f } },
    { 500, { 0.01258f, 0.10714f, 0.73633f }, { 0.3106f, 0.7692f } },
    { 498, { 0.04941f, 0.11973f, 0.73633f }, { 0.3106f, 0.8991f } },
    { 496, { 0.07817f, 0.14488f, 0.73633f }, { 0.3106f, 0.9694f } },
    { 494, { 0.09522f, 0.17992f, 0.73633f }, { 0.3106f, 0.9694f } },
    { 492, { 0.09794f, 0.21766f, 0.73633f }, { 0.3106f, 0.8991f } },
    { 522, { 0.08535f, 0.25449f, 0.73633f }, { 0.3106f, 0.7692f } },
    { 520, { 0.06020f, 0.28324f, 0.73633f }, { 0.3106f, 0.5995f } },
    { 518, { 0.02515f, 0.30030f, 0.73633f }, { 0.3106f, 0.4158f } },
    { 516, { -0.01258f, 0.30302f, 0.73633f }, { 0.3106f, 0.2461f } },
    { 514, { -0.04941f, 0.29043f, 0.73633f }, { 0.3106f, 0.1162f } },
    { 512, { -0.07817f, 0.26528f, 0.73633f }, { 0.3106f, 0.0459f } },
    { 510, { -0.09522f, 0.23023f, 0.73633f }, { 0.3106f, 0.0459f } },
    { 508, { -0.09794f, 0.19250f, 0.73633f }, { 0.3106f, 0.1162f } },
};
static const uint16_t k_ts2_minigun_bore_p0s0[] = {
    540, 0x8000, 542, 540, 0x8001, 0x8000, 542, 0x8002, 544, 542, 0x8000, 0x8002,
    544, 0x8003, 546, 544, 0x8002, 0x8003, 546, 0x8004, 548, 546, 0x8003, 0x8004,
    548, 0x8005, 550, 548, 0x8004, 0x8005, 550, 0x8006, 552, 550, 0x8005, 0x8006,
    552, 0x8007, 554, 552, 0x8006, 0x8007, 554, 0x8008, 556, 554, 0x8007, 0x8008,
    556, 0x8009, 526, 556, 0x8008, 0x8009, 526, 0x800A, 528, 526, 0x8009, 0x800A,
    528, 0x800B, 530, 528, 0x800A, 0x800B, 530, 0x800C, 532, 530, 0x800B, 0x800C,
    532, 0x800D, 534, 532, 0x800C, 0x800D, 534, 0x800E, 536, 534, 0x800D, 0x800E,
    536, 0x800F, 538, 536, 0x800E, 0x800F, 538, 0x8001, 540, 538, 0x800F, 0x8001,
    0x8000, 0x8001, 0x8010, 0x8001, 0x8011, 0x8010, 0x8001, 0x800F, 0x8011, 0x800F, 0x8012, 0x8011,
    0x800F, 0x800E, 0x8012, 0x800E, 0x8013, 0x8012, 0x800E, 0x800D, 0x8013, 0x800D, 0x8014, 0x8013,
    0x800D, 0x800C, 0x8014, 0x800C, 0x8015, 0x8014, 0x800C, 0x800B, 0x8015, 0x800B, 0x8016, 0x8015,
    0x800B, 0x800A, 0x8016, 0x800A, 0x8017, 0x8016, 0x8010, 0x8018, 0x8000, 0x8018, 0x8002, 0x8000,
    0x8018, 0x8019, 0x8002, 0x8019, 0x8003, 0x8002, 0x8019, 0x801A, 0x8003, 0x801A, 0x8004, 0x8003,
    0x801A, 0x801B, 0x8004, 0x801B, 0x8005, 0x8004, 0x801B, 0x801C, 0x8005, 0x801C, 0x8006, 0x8005,
    0x801C, 0x801D, 0x8006, 0x801D, 0x8007, 0x8006, 0x801D, 0x801E, 0x8007, 0x801E, 0x8008, 0x8007,
    0x801E, 0x801F, 0x8008, 0x801F, 0x8009, 0x8008, 0x801F, 0x8017, 0x8009, 0x8017, 0x800A, 0x8009,
    0x8020, 0x8021, 0x8022, 0x8021, 0x8023, 0x8022, 0x8021, 0x8024, 0x8023, 0x8024, 0x8025, 0x8023,
    0x8024, 0x8026, 0x8025, 0x8026, 0x8027, 0x8025, 0x8026, 0x8028, 0x8027, 0x8028, 0x8029, 0x8027,
    0x8028, 0x802A, 0x8029, 0x802A, 0x802B, 0x8029, 0x802A, 0x802C, 0x802B, 0x802C, 0x802D, 0x802B,
    0x802C, 0x802E, 0x802D, 0x802E, 0x802F, 0x802D, 0x8022, 0x8030, 0x8020, 0x8030, 0x8031, 0x8020,
    0x8030, 0x8032, 0x8031, 0x8032, 0x8033, 0x8031, 0x8032, 0x8034, 0x8033, 0x8034, 0x8035, 0x8033,
    0x8034, 0x8036, 0x8035, 0x8036, 0x8037, 0x8035, 0x8036, 0x8038, 0x8037, 0x8038, 0x8039, 0x8037,
    0x8038, 0x803A, 0x8039, 0x803A, 0x803B, 0x8039, 0x803A, 0x803C, 0x803B, 0x803C, 0x803D, 0x803B,
    0x803C, 0x803E, 0x803D, 0x803E, 0x803F, 0x803D, 0x803E, 0x802F, 0x803F, 0x802F, 0x802E, 0x803F,
    0x8040, 0x8041, 0x8042, 0x8041, 0x8043, 0x8042, 0x8043, 0x8044, 0x8042, 0x8044, 0x8045, 0x8042,
    0x8045, 0x8046, 0x8042, 0x8046, 0x8047, 0x8042, 0x8047, 0x8048, 0x8042, 0x8048, 0x8049, 0x8042,
    0x8049, 0x804A, 0x8042, 0x804A, 0x804B, 0x8042, 0x804B, 0x804C, 0x8042, 0x804C, 0x804D, 0x8042,
    0x804D, 0x804E, 0x8042, 0x804E, 0x804F, 0x8042,
};
static const XboxVrGunVertex k_ts2_minigun_bore_p1s0_v[] = {   /* black: piece 1 section 0 */
    { 124, { -0.05864f, 0.14258f, 1.17359f }, { 0.5621f, 0.3327f } },
    { 122, { -0.05498f, 0.13181f, 1.17359f }, { 0.5621f, 0.4990f } },
    { 126, { -0.05498f, 0.15335f, 1.17359f }, { 0.5621f, 0.1663f } },
    { 104, { -0.04690f, 0.16143f, 1.17359f }, { 0.5621f, 1.9413f } },
    { 106, { -0.03613f, 0.16508f, 1.17359f }, { 0.5621f, 1.8298f } },
    { 108, { -0.02536f, 0.16143f, 1.17359f }, { 0.5621f, 1.6635f } },
    { 110, { -0.01728f, 0.15335f, 1.17359f }, { 0.5621f, 1.4971f } },
    { 112, { -0.01363f, 0.14258f, 1.17359f }, { 0.5621f, 1.3308f } },
    { 114, { -0.01728f, 0.13181f, 1.17359f }, { 0.5621f, 1.1644f } },
    { 116, { -0.02536f, 0.12373f, 1.17359f }, { 0.5621f, 0.9981f } },
    { 118, { -0.03613f, 0.12007f, 1.17359f }, { 0.5621f, 0.8317f } },
    { 120, { -0.04690f, 0.12373f, 1.17359f }, { 0.5621f, 0.6654f } },
    { 123, { -0.05498f, 0.13181f, 0.16699f }, { 0.1577f, 0.4990f } },
    { 125, { -0.05864f, 0.14258f, 0.16699f }, { 0.1577f, 0.3327f } },
    { 127, { -0.05498f, 0.15335f, 0.16699f }, { 0.1577f, 0.1663f } },
    { 129, { -0.04690f, 0.16143f, 0.16699f }, { 0.1577f, 0.0862f } },
    { 121, { -0.04690f, 0.12373f, 0.16699f }, { 0.1577f, 0.6654f } },
    { 119, { -0.03613f, 0.12007f, 0.16699f }, { 0.1577f, 0.8317f } },
    { 117, { -0.02536f, 0.12373f, 0.16699f }, { 0.1577f, 0.9981f } },
    { 115, { -0.01728f, 0.13181f, 0.16699f }, { 0.1577f, 1.1644f } },
    { 113, { -0.01363f, 0.14258f, 0.16699f }, { 0.1577f, 1.3308f } },
    { 111, { -0.01728f, 0.15335f, 0.16699f }, { 0.1577f, 1.4971f } },
    { 109, { -0.02536f, 0.16143f, 0.16699f }, { 0.1577f, 1.6635f } },
    { 107, { -0.03613f, 0.16508f, 0.16699f }, { 0.1577f, 1.8298f } },
    { 150, { 0.03074f, 0.12100f, 1.17359f }, { 0.5621f, 0.3327f } },
    { 148, { 0.04153f, 0.12100f, 1.17359f }, { 0.5621f, 0.4990f } },
    { 152, { 0.02088f, 0.12733f, 1.17359f }, { 0.5621f, 0.1663f } },
    { 130, { 0.01455f, 0.13718f, 1.17359f }, { 0.5621f, 1.9413f } },
    { 132, { 0.01455f, 0.14797f, 1.17359f }, { 0.5621f, 1.8298f } },
    { 134, { 0.02088f, 0.15783f, 1.17359f }, { 0.5621f, 1.6635f } },
    { 136, { 0.03074f, 0.16416f, 1.17359f }, { 0.5621f, 1.4971f } },
    { 138, { 0.04153f, 0.16416f, 1.17359f }, { 0.5621f, 1.3308f } },
    { 140, { 0.05138f, 0.15783f, 1.17359f }, { 0.5621f, 1.1644f } },
    { 142, { 0.05771f, 0.14797f, 1.17359f }, { 0.5621f, 0.9981f } },
    { 144, { 0.05771f, 0.13718f, 1.17359f }, { 0.5621f, 0.8317f } },
    { 146, { 0.05138f, 0.12733f, 1.17359f }, { 0.5621f, 0.6654f } },
    { 149, { 0.04153f, 0.12100f, 0.16699f }, { 0.1577f, 0.4990f } },
    { 151, { 0.03074f, 0.12100f, 0.16699f }, { 0.1577f, 0.3327f } },
    { 153, { 0.02088f, 0.12733f, 0.16699f }, { 0.1577f, 0.1663f } },
    { 155, { 0.01455f, 0.13718f, 0.16699f }, { 0.1577f, 0.0862f } },
    { 147, { 0.05138f, 0.12733f, 0.16699f }, { 0.1577f, 0.6654f } },
    { 145, { 0.05771f, 0.13718f, 0.16699f }, { 0.1577f, 0.8317f } },
    { 143, { 0.05771f, 0.14797f, 0.16699f }, { 0.1577f, 0.9981f } },
    { 141, { 0.05138f, 0.15783f, 0.16699f }, { 0.1577f, 1.1644f } },
    { 139, { 0.04153f, 0.16416f, 0.16699f }, { 0.1577f, 1.3308f } },
    { 137, { 0.03074f, 0.16416f, 0.16699f }, { 0.1577f, 1.4971f } },
    { 135, { 0.02088f, 0.15783f, 0.16699f }, { 0.1577f, 1.6635f } },
    { 133, { 0.01455f, 0.14797f, 0.16699f }, { 0.1577f, 1.8298f } },
    { 20, { 0.09111f, 0.19431f, 1.17359f }, { 0.5621f, 0.3327f } },
    { 18, { 0.09477f, 0.20508f, 1.17359f }, { 0.5621f, 0.4990f } },
    { 22, { 0.08304f, 0.18623f, 1.17359f }, { 0.5621f, 0.1663f } },
    { 0, { 0.07227f, 0.18257f, 1.17359f }, { 0.5621f, 1.9413f } },
    { 2, { 0.06149f, 0.18623f, 1.17359f }, { 0.5621f, 1.8298f } },
    { 4, { 0.05342f, 0.19431f, 1.17359f }, { 0.5621f, 1.6635f } },
    { 6, { 0.04976f, 0.20508f, 1.17359f }, { 0.5621f, 1.4971f } },
    { 8, { 0.05342f, 0.21585f, 1.17359f }, { 0.5621f, 1.3308f } },
    { 10, { 0.06149f, 0.22393f, 1.17359f }, { 0.5621f, 1.1644f } },
    { 12, { 0.07227f, 0.22758f, 1.17359f }, { 0.5621f, 0.9981f } },
    { 14, { 0.08304f, 0.22393f, 1.17359f }, { 0.5621f, 0.8317f } },
    { 16, { 0.09111f, 0.21585f, 1.17359f }, { 0.5621f, 0.6654f } },
    { 19, { 0.09477f, 0.20508f, 0.16699f }, { 0.1577f, 0.4990f } },
    { 21, { 0.09111f, 0.19431f, 0.16699f }, { 0.1577f, 0.3327f } },
    { 23, { 0.08304f, 0.18623f, 0.16699f }, { 0.1577f, 0.1663f } },
    { 25, { 0.07227f, 0.18257f, 0.16699f }, { 0.1577f, 0.0862f } },
    { 17, { 0.09111f, 0.21585f, 0.16699f }, { 0.1577f, 0.6654f } },
    { 15, { 0.08304f, 0.22393f, 0.16699f }, { 0.1577f, 0.8317f } },
    { 13, { 0.07227f, 0.22758f, 0.16699f }, { 0.1577f, 0.9981f } },
    { 11, { 0.06149f, 0.22393f, 0.16699f }, { 0.1577f, 1.1644f } },
    { 9, { 0.05342f, 0.21585f, 0.16699f }, { 0.1577f, 1.3308f } },
    { 7, { 0.04976f, 0.20508f, 0.16699f }, { 0.1577f, 1.4971f } },
    { 5, { 0.05342f, 0.19431f, 0.16699f }, { 0.1577f, 1.6635f } },
    { 3, { 0.06149f, 0.18623f, 0.16699f }, { 0.1577f, 1.8298f } },
    { 98, { -0.08304f, 0.22393f, 1.17359f }, { 0.5621f, 0.3327f } },
    { 96, { -0.09111f, 0.21585f, 1.17359f }, { 0.5621f, 0.4990f } },
    { 100, { -0.07227f, 0.22758f, 1.17359f }, { 0.5621f, 0.1663f } },
    { 78, { -0.06149f, 0.22393f, 1.17359f }, { 0.5621f, 1.9413f } },
    { 80, { -0.05342f, 0.21585f, 1.17359f }, { 0.5621f, 1.8298f } },
    { 82, { -0.04976f, 0.20508f, 1.17359f }, { 0.5621f, 1.6635f } },
    { 84, { -0.05342f, 0.19431f, 1.17359f }, { 0.5621f, 1.4971f } },
    { 86, { -0.06149f, 0.18623f, 1.17359f }, { 0.5621f, 1.3308f } },
    { 88, { -0.07227f, 0.18257f, 1.17359f }, { 0.5621f, 1.1644f } },
    { 90, { -0.08304f, 0.18623f, 1.17359f }, { 0.5621f, 0.9981f } },
    { 92, { -0.09111f, 0.19431f, 1.17359f }, { 0.5621f, 0.8317f } },
    { 94, { -0.09477f, 0.20508f, 1.17359f }, { 0.5621f, 0.6654f } },
    { 97, { -0.09111f, 0.21585f, 0.16699f }, { 0.1577f, 0.4990f } },
    { 99, { -0.08304f, 0.22393f, 0.16699f }, { 0.1577f, 0.3327f } },
    { 101, { -0.07227f, 0.22758f, 0.16699f }, { 0.1577f, 0.1663f } },
    { 103, { -0.06149f, 0.22393f, 0.16699f }, { 0.1577f, 0.0862f } },
    { 95, { -0.09477f, 0.20508f, 0.16699f }, { 0.1577f, 0.6654f } },
    { 93, { -0.09111f, 0.19431f, 0.16699f }, { 0.1577f, 0.8317f } },
    { 91, { -0.08304f, 0.18623f, 0.16699f }, { 0.1577f, 0.9981f } },
    { 89, { -0.07227f, 0.18257f, 0.16699f }, { 0.1577f, 1.1644f } },
    { 87, { -0.06149f, 0.18623f, 0.16699f }, { 0.1577f, 1.3308f } },
    { 85, { -0.05342f, 0.19431f, 0.16699f }, { 0.1577f, 1.4971f } },
    { 83, { -0.04976f, 0.20508f, 0.16699f }, { 0.1577f, 1.6635f } },
    { 81, { -0.05342f, 0.21585f, 0.16699f }, { 0.1577f, 1.8298f } },
    { 46, { 0.05771f, 0.27297f, 1.17359f }, { 0.5621f, 0.3327f } },
    { 44, { 0.05138f, 0.28283f, 1.17359f }, { 0.5621f, 0.4990f } },
    { 48, { 0.05771f, 0.26218f, 1.17359f }, { 0.5621f, 0.1663f } },
    { 26, { 0.05138f, 0.25233f, 1.17359f }, { 0.5621f, 1.9413f } },
    { 28, { 0.04153f, 0.24600f, 1.17359f }, { 0.5621f, 1.8298f } },
    { 30, { 0.03074f, 0.24600f, 1.17359f }, { 0.5621f, 1.6635f } },
    { 32, { 0.02088f, 0.25233f, 1.17359f }, { 0.5621f, 1.4971f } },
    { 34, { 0.01455f, 0.26218f, 1.17359f }, { 0.5621f, 1.3308f } },
    { 36, { 0.01455f, 0.27297f, 1.17359f }, { 0.5621f, 1.1644f } },
    { 38, { 0.02088f, 0.28283f, 1.17359f }, { 0.5621f, 0.9981f } },
    { 40, { 0.03074f, 0.28916f, 1.17359f }, { 0.5621f, 0.8317f } },
    { 42, { 0.04153f, 0.28916f, 1.17359f }, { 0.5621f, 0.6654f } },
    { 45, { 0.05138f, 0.28283f, 0.16699f }, { 0.1577f, 0.4990f } },
    { 47, { 0.05771f, 0.27297f, 0.16699f }, { 0.1577f, 0.3327f } },
    { 49, { 0.05771f, 0.26218f, 0.16699f }, { 0.1577f, 0.1663f } },
    { 51, { 0.05138f, 0.25233f, 0.16699f }, { 0.1577f, 0.0862f } },
    { 43, { 0.04153f, 0.28916f, 0.16699f }, { 0.1577f, 0.6654f } },
    { 41, { 0.03074f, 0.28916f, 0.16699f }, { 0.1577f, 0.8317f } },
    { 39, { 0.02088f, 0.28283f, 0.16699f }, { 0.1577f, 0.9981f } },
    { 37, { 0.01455f, 0.27297f, 0.16699f }, { 0.1577f, 1.1644f } },
    { 35, { 0.01455f, 0.26218f, 0.16699f }, { 0.1577f, 1.3308f } },
    { 33, { 0.02088f, 0.25233f, 0.16699f }, { 0.1577f, 1.4971f } },
    { 31, { 0.03074f, 0.24600f, 0.16699f }, { 0.1577f, 1.6635f } },
    { 29, { 0.04153f, 0.24600f, 0.16699f }, { 0.1577f, 1.8298f } },
    { 72, { -0.03613f, 0.29008f, 1.17359f }, { 0.5621f, 0.3327f } },
    { 70, { -0.04690f, 0.28643f, 1.17359f }, { 0.5621f, 0.4990f } },
    { 74, { -0.02536f, 0.28643f, 1.17359f }, { 0.5621f, 0.1663f } },
    { 52, { -0.01728f, 0.27835f, 1.17359f }, { 0.5621f, 1.9413f } },
    { 54, { -0.01363f, 0.26758f, 1.17359f }, { 0.5621f, 1.8298f } },
    { 56, { -0.01728f, 0.25681f, 1.17359f }, { 0.5621f, 1.6635f } },
    { 58, { -0.02536f, 0.24873f, 1.17359f }, { 0.5621f, 1.4971f } },
    { 60, { -0.03613f, 0.24507f, 1.17359f }, { 0.5621f, 1.3308f } },
    { 62, { -0.04690f, 0.24873f, 1.17359f }, { 0.5621f, 1.1644f } },
    { 64, { -0.05498f, 0.25681f, 1.17359f }, { 0.5621f, 0.9981f } },
    { 66, { -0.05864f, 0.26758f, 1.17359f }, { 0.5621f, 0.8317f } },
    { 68, { -0.05498f, 0.27835f, 1.17359f }, { 0.5621f, 0.6654f } },
    { 71, { -0.04690f, 0.28643f, 0.16699f }, { 0.1577f, 0.4990f } },
    { 73, { -0.03613f, 0.29008f, 0.16699f }, { 0.1577f, 0.3327f } },
    { 75, { -0.02536f, 0.28643f, 0.16699f }, { 0.1577f, 0.1663f } },
    { 77, { -0.01728f, 0.27835f, 0.16699f }, { 0.1577f, 0.0862f } },
    { 69, { -0.05498f, 0.27835f, 0.16699f }, { 0.1577f, 0.6654f } },
    { 67, { -0.05864f, 0.26758f, 0.16699f }, { 0.1577f, 0.8317f } },
    { 65, { -0.05498f, 0.25681f, 0.16699f }, { 0.1577f, 0.9981f } },
    { 63, { -0.04690f, 0.24873f, 0.16699f }, { 0.1577f, 1.1644f } },
    { 61, { -0.03613f, 0.24507f, 0.16699f }, { 0.1577f, 1.3308f } },
    { 59, { -0.02536f, 0.24873f, 0.16699f }, { 0.1577f, 1.4971f } },
    { 57, { -0.01728f, 0.25681f, 0.16699f }, { 0.1577f, 1.6635f } },
    { 55, { -0.01363f, 0.26758f, 0.16699f }, { 0.1577f, 1.8298f } },
};
static const uint16_t k_ts2_minigun_bore_p1s0[] = {
    122, 0x8000, 124, 122, 0x8001, 0x8000, 124, 0x8002, 126, 124, 0x8000, 0x8002,
    126, 0x8003, 104, 126, 0x8002, 0x8003, 104, 0x8004, 106, 104, 0x8003, 0x8004,
    106, 0x8005, 108, 106, 0x8004, 0x8005, 108, 0x8006, 110, 108, 0x8005, 0x8006,
    110, 0x8007, 112, 110, 0x8006, 0x8007, 112, 0x8008, 114, 112, 0x8007, 0x8008,
    114, 0x8009, 116, 114, 0x8008, 0x8009, 116, 0x800A, 118, 116, 0x8009, 0x800A,
    118, 0x800B, 120, 118, 0x800A, 0x800B, 120, 0x8001, 122, 120, 0x800B, 0x8001,
    0x8001, 0x800C, 0x8000, 0x800C, 0x800D, 0x8000, 0x800D, 0x8002, 0x8000, 0x800D, 0x800E, 0x8002,
    0x800E, 0x8003, 0x8002, 0x800E, 0x800F, 0x8003, 0x8001, 0x8010, 0x800C, 0x8001, 0x800B, 0x8010,
    0x800B, 0x8011, 0x8010, 0x800B, 0x800A, 0x8011, 0x800A, 0x8012, 0x8011, 0x800A, 0x8009, 0x8012,
    0x8009, 0x8013, 0x8012, 0x8009, 0x8008, 0x8013, 0x8008, 0x8014, 0x8013, 0x8008, 0x8007, 0x8014,
    0x8007, 0x8015, 0x8014, 0x8007, 0x8006, 0x8015, 0x8006, 0x8016, 0x8015, 0x8006, 0x8005, 0x8016,
    0x8005, 0x8017, 0x8016, 0x8005, 0x8004, 0x8017, 0x8004, 0x800F, 0x8017, 0x8004, 0x8003, 0x800F,
    0x800E, 0x800D, 0x800F, 0x800F, 0x800D, 0x8017, 0x8017, 0x800D, 0x8016, 0x8016, 0x800D, 0x8015,
    0x8015, 0x800D, 0x8014, 0x8014, 0x800D, 0x8013, 0x8013, 0x800D, 0x8012, 0x8012, 0x800D, 0x8011,
    0x8011, 0x800D, 0x8010, 0x8010, 0x800D, 0x800C, 148, 0x8018, 150, 148, 0x8019, 0x8018,
    150, 0x801A, 152, 150, 0x8018, 0x801A, 152, 0x801B, 130, 152, 0x801A, 0x801B,
    130, 0x801C, 132, 130, 0x801B, 0x801C, 132, 0x801D, 134, 132, 0x801C, 0x801D,
    134, 0x801E, 136, 134, 0x801D, 0x801E, 136, 0x801F, 138, 136, 0x801E, 0x801F,
    138, 0x8020, 140, 138, 0x801F, 0x8020, 140, 0x8021, 142, 140, 0x8020, 0x8021,
    142, 0x8022, 144, 142, 0x8021, 0x8022, 144, 0x8023, 146, 144, 0x8022, 0x8023,
    146, 0x8019, 148, 146, 0x8023, 0x8019, 0x8019, 0x8024, 0x8018, 0x8024, 0x8025, 0x8018,
    0x8025, 0x801A, 0x8018, 0x8025, 0x8026, 0x801A, 0x8026, 0x801B, 0x801A, 0x8026, 0x8027, 0x801B,
    0x8019, 0x8028, 0x8024, 0x8019, 0x8023, 0x8028, 0x8023, 0x8029, 0x8028, 0x8023, 0x8022, 0x8029,
    0x8022, 0x802A, 0x8029, 0x8022, 0x8021, 0x802A, 0x8021, 0x802B, 0x802A, 0x8021, 0x8020, 0x802B,
    0x8020, 0x802C, 0x802B, 0x8020, 0x801F, 0x802C, 0x801F, 0x802D, 0x802C, 0x801F, 0x801E, 0x802D,
    0x801E, 0x802E, 0x802D, 0x801E, 0x801D, 0x802E, 0x801D, 0x802F, 0x802E, 0x801D, 0x801C, 0x802F,
    0x801C, 0x8027, 0x802F, 0x801C, 0x801B, 0x8027, 0x8026, 0x8025, 0x8027, 0x8027, 0x8025, 0x802F,
    0x802F, 0x8025, 0x802E, 0x802E, 0x8025, 0x802D, 0x802D, 0x8025, 0x802C, 0x802C, 0x8025, 0x802B,
    0x802B, 0x8025, 0x802A, 0x802A, 0x8025, 0x8029, 0x8029, 0x8025, 0x8028, 0x8028, 0x8025, 0x8024,
    18, 0x8030, 20, 18, 0x8031, 0x8030, 20, 0x8032, 22, 20, 0x8030, 0x8032,
    22, 0x8033, 0, 22, 0x8032, 0x8033, 0, 0x8034, 2, 0, 0x8033, 0x8034,
    2, 0x8035, 4, 2, 0x8034, 0x8035, 4, 0x8036, 6, 4, 0x8035, 0x8036,
    6, 0x8037, 8, 6, 0x8036, 0x8037, 8, 0x8038, 10, 8, 0x8037, 0x8038,
    10, 0x8039, 12, 10, 0x8038, 0x8039, 12, 0x803A, 14, 12, 0x8039, 0x803A,
    14, 0x803B, 16, 14, 0x803A, 0x803B, 16, 0x8031, 18, 16, 0x803B, 0x8031,
    0x8031, 0x803C, 0x8030, 0x803C, 0x803D, 0x8030, 0x803D, 0x8032, 0x8030, 0x803D, 0x803E, 0x8032,
    0x803E, 0x8033, 0x8032, 0x803E, 0x803F, 0x8033, 0x8031, 0x8040, 0x803C, 0x8031, 0x803B, 0x8040,
    0x803B, 0x8041, 0x8040, 0x803B, 0x803A, 0x8041, 0x803A, 0x8042, 0x8041, 0x803A, 0x8039, 0x8042,
    0x8039, 0x8043, 0x8042, 0x8039, 0x8038, 0x8043, 0x8038, 0x8044, 0x8043, 0x8038, 0x8037, 0x8044,
    0x8037, 0x8045, 0x8044, 0x8037, 0x8036, 0x8045, 0x8036, 0x8046, 0x8045, 0x8036, 0x8035, 0x8046,
    0x8035, 0x8047, 0x8046, 0x8035, 0x8034, 0x8047, 0x8034, 0x803F, 0x8047, 0x8034, 0x8033, 0x803F,
    0x803E, 0x803D, 0x803F, 0x803F, 0x803D, 0x8047, 0x8047, 0x803D, 0x8046, 0x8046, 0x803D, 0x8045,
    0x8045, 0x803D, 0x8044, 0x8044, 0x803D, 0x8043, 0x8043, 0x803D, 0x8042, 0x8042, 0x803D, 0x8041,
    0x8041, 0x803D, 0x8040, 0x8040, 0x803D, 0x803C, 96, 0x8048, 98, 96, 0x8049, 0x8048,
    98, 0x804A, 100, 98, 0x8048, 0x804A, 100, 0x804B, 78, 100, 0x804A, 0x804B,
    78, 0x804C, 80, 78, 0x804B, 0x804C, 80, 0x804D, 82, 80, 0x804C, 0x804D,
    82, 0x804E, 84, 82, 0x804D, 0x804E, 84, 0x804F, 86, 84, 0x804E, 0x804F,
    86, 0x8050, 88, 86, 0x804F, 0x8050, 88, 0x8051, 90, 88, 0x8050, 0x8051,
    90, 0x8052, 92, 90, 0x8051, 0x8052, 92, 0x8053, 94, 92, 0x8052, 0x8053,
    94, 0x8049, 96, 94, 0x8053, 0x8049, 0x8049, 0x8054, 0x8048, 0x8054, 0x8055, 0x8048,
    0x8055, 0x804A, 0x8048, 0x8055, 0x8056, 0x804A, 0x8056, 0x804B, 0x804A, 0x8056, 0x8057, 0x804B,
    0x8049, 0x8058, 0x8054, 0x8049, 0x8053, 0x8058, 0x8053, 0x8059, 0x8058, 0x8053, 0x8052, 0x8059,
    0x8052, 0x805A, 0x8059, 0x8052, 0x8051, 0x805A, 0x8051, 0x805B, 0x805A, 0x8051, 0x8050, 0x805B,
    0x8050, 0x805C, 0x805B, 0x8050, 0x804F, 0x805C, 0x804F, 0x805D, 0x805C, 0x804F, 0x804E, 0x805D,
    0x804E, 0x805E, 0x805D, 0x804E, 0x804D, 0x805E, 0x804D, 0x805F, 0x805E, 0x804D, 0x804C, 0x805F,
    0x804C, 0x8057, 0x805F, 0x804C, 0x804B, 0x8057, 0x8056, 0x8055, 0x8057, 0x8057, 0x8055, 0x805F,
    0x805F, 0x8055, 0x805E, 0x805E, 0x8055, 0x805D, 0x805D, 0x8055, 0x805C, 0x805C, 0x8055, 0x805B,
    0x805B, 0x8055, 0x805A, 0x805A, 0x8055, 0x8059, 0x8059, 0x8055, 0x8058, 0x8058, 0x8055, 0x8054,
    44, 0x8060, 46, 44, 0x8061, 0x8060, 46, 0x8062, 48, 46, 0x8060, 0x8062,
    48, 0x8063, 26, 48, 0x8062, 0x8063, 26, 0x8064, 28, 26, 0x8063, 0x8064,
    28, 0x8065, 30, 28, 0x8064, 0x8065, 30, 0x8066, 32, 30, 0x8065, 0x8066,
    32, 0x8067, 34, 32, 0x8066, 0x8067, 34, 0x8068, 36, 34, 0x8067, 0x8068,
    36, 0x8069, 38, 36, 0x8068, 0x8069, 38, 0x806A, 40, 38, 0x8069, 0x806A,
    40, 0x806B, 42, 40, 0x806A, 0x806B, 42, 0x8061, 44, 42, 0x806B, 0x8061,
    0x8061, 0x806C, 0x8060, 0x806C, 0x806D, 0x8060, 0x806D, 0x8062, 0x8060, 0x806D, 0x806E, 0x8062,
    0x806E, 0x8063, 0x8062, 0x806E, 0x806F, 0x8063, 0x8061, 0x8070, 0x806C, 0x8061, 0x806B, 0x8070,
    0x806B, 0x8071, 0x8070, 0x806B, 0x806A, 0x8071, 0x806A, 0x8072, 0x8071, 0x806A, 0x8069, 0x8072,
    0x8069, 0x8073, 0x8072, 0x8069, 0x8068, 0x8073, 0x8068, 0x8074, 0x8073, 0x8068, 0x8067, 0x8074,
    0x8067, 0x8075, 0x8074, 0x8067, 0x8066, 0x8075, 0x8066, 0x8076, 0x8075, 0x8066, 0x8065, 0x8076,
    0x8065, 0x8077, 0x8076, 0x8065, 0x8064, 0x8077, 0x8064, 0x806F, 0x8077, 0x8064, 0x8063, 0x806F,
    0x806E, 0x806D, 0x806F, 0x806F, 0x806D, 0x8077, 0x8077, 0x806D, 0x8076, 0x8076, 0x806D, 0x8075,
    0x8075, 0x806D, 0x8074, 0x8074, 0x806D, 0x8073, 0x8073, 0x806D, 0x8072, 0x8072, 0x806D, 0x8071,
    0x8071, 0x806D, 0x8070, 0x8070, 0x806D, 0x806C, 70, 0x8078, 72, 70, 0x8079, 0x8078,
    72, 0x807A, 74, 72, 0x8078, 0x807A, 74, 0x807B, 52, 74, 0x807A, 0x807B,
    52, 0x807C, 54, 52, 0x807B, 0x807C, 54, 0x807D, 56, 54, 0x807C, 0x807D,
    56, 0x807E, 58, 56, 0x807D, 0x807E, 58, 0x807F, 60, 58, 0x807E, 0x807F,
    60, 0x8080, 62, 60, 0x807F, 0x8080, 62, 0x8081, 64, 62, 0x8080, 0x8081,
    64, 0x8082, 66, 64, 0x8081, 0x8082, 66, 0x8083, 68, 66, 0x8082, 0x8083,
    68, 0x8079, 70, 68, 0x8083, 0x8079, 0x8079, 0x8084, 0x8078, 0x8084, 0x8085, 0x8078,
    0x8085, 0x807A, 0x8078, 0x8085, 0x8086, 0x807A, 0x8086, 0x807B, 0x807A, 0x8086, 0x8087, 0x807B,
    0x8079, 0x8088, 0x8084, 0x8079, 0x8083, 0x8088, 0x8083, 0x8089, 0x8088, 0x8083, 0x8082, 0x8089,
    0x8082, 0x808A, 0x8089, 0x8082, 0x8081, 0x808A, 0x8081, 0x808B, 0x808A, 0x8081, 0x8080, 0x808B,
    0x8080, 0x808C, 0x808B, 0x8080, 0x807F, 0x808C, 0x807F, 0x808D, 0x808C, 0x807F, 0x807E, 0x808D,
    0x807E, 0x808E, 0x808D, 0x807E, 0x807D, 0x808E, 0x807D, 0x808F, 0x808E, 0x807D, 0x807C, 0x808F,
    0x807C, 0x8087, 0x808F, 0x807C, 0x807B, 0x8087, 0x8086, 0x8085, 0x8087, 0x8087, 0x8085, 0x808F,
    0x808F, 0x8085, 0x808E, 0x808E, 0x8085, 0x808D, 0x808D, 0x8085, 0x808C, 0x808C, 0x8085, 0x808B,
    0x808B, 0x8085, 0x808A, 0x808A, 0x8085, 0x8089, 0x8089, 0x8085, 0x8088, 0x8088, 0x8085, 0x8084,
};
/* Garrett Revolver: the barrel, from the muzzle to the cylinder's face. */
static const XboxVrGunVertex k_ts2_magnum_bore_p0s0_v[] = {   /* black: piece 0 section 0 */
    { 160, { -0.02013f, 0.06045f, 0.75756f }, { -0.0041f, 1.4979f } },
    { 162, { -0.01151f, 0.05180f, 0.75756f }, { -0.0041f, 1.6645f } },
    { 158, { -0.02295f, 0.07338f, 0.75756f }, { -0.0041f, 1.3314f } },
    { 156, { -0.02012f, 0.08488f, 0.75756f }, { -0.0041f, 1.1650f } },
    { 154, { -0.01151f, 0.09352f, 0.75756f }, { -0.0041f, 0.9987f } },
    { 152, { 0.00000f, 0.09639f, 0.75756f }, { -0.0041f, 0.8324f } },
    { 150, { 0.01151f, 0.09352f, 0.75756f }, { -0.0041f, 0.6662f } },
    { 148, { 0.02012f, 0.08488f, 0.75756f }, { -0.0041f, 0.4999f } },
    { 146, { 0.02295f, 0.07338f, 0.75756f }, { -0.0041f, 0.3335f } },
    { 144, { 0.02013f, 0.06045f, 0.75756f }, { -0.0041f, 0.1669f } },
    { 166, { 0.01151f, 0.05180f, 0.75756f }, { -0.0041f, 1.9979f } },
    { 164, { 0.00000f, 0.04892f, 0.75756f }, { -0.0041f, 1.8312f } },
    { 159, { -0.02013f, 0.06045f, 0.26562f }, { 1.7897f, 1.4987f } },
    { 161, { -0.01151f, 0.05180f, 0.26562f }, { 1.7897f, 1.6650f } },
    { 163, { 0.00000f, 0.04892f, 0.26562f }, { 1.7897f, 1.8312f } },
    { 165, { 0.01151f, 0.05180f, 0.26562f }, { 1.7897f, 1.9975f } },
    { 157, { -0.02295f, 0.07338f, 0.26562f }, { 1.7897f, 1.3322f } },
    { 155, { -0.02012f, 0.08488f, 0.26562f }, { 1.7897f, 1.1657f } },
    { 153, { -0.01151f, 0.09352f, 0.26562f }, { 1.7897f, 0.9991f } },
    { 151, { 0.00000f, 0.09639f, 0.26562f }, { 1.7897f, 0.8324f } },
    { 149, { 0.01151f, 0.09352f, 0.26562f }, { 1.7897f, 0.6657f } },
    { 147, { 0.02012f, 0.08488f, 0.26562f }, { 1.7897f, 0.4991f } },
    { 145, { 0.02295f, 0.07338f, 0.26562f }, { 1.7897f, 0.3326f } },
    { 143, { 0.02013f, 0.06045f, 0.26562f }, { 1.7897f, 0.1662f } },
    { 302, { 0.02465f, 0.06324f, 0.52188f }, { 0.2460f, 1.0252f } },
    { 301, { 0.01866f, 0.05903f, 0.50156f }, { 0.2890f, 1.1863f } },
    { 303, { 0.02465f, 0.06324f, 0.50156f }, { 0.2890f, 1.0252f } },
    { 300, { 0.01866f, 0.05903f, 0.52188f }, { 0.2460f, 1.1863f } },
    { 299, { 0.01739f, 0.05310f, 0.50156f }, { 0.2890f, 1.3473f } },
    { 298, { 0.01739f, 0.05310f, 0.52188f }, { 0.2460f, 1.3473f } },
    { 170, { -0.01304f, 0.05021f, 0.71719f }, { 1.0000f, -0.0001f } },
    { 171, { -0.02324f, 0.05887f, 0.74531f }, { -0.0000f, 0.1204f } },
    { 169, { -0.01304f, 0.05021f, 0.74531f }, { -0.0000f, -0.0001f } },
    { 172, { -0.02324f, 0.05887f, 0.71719f }, { 1.0000f, 0.1204f } },
    { 173, { -0.02608f, 0.07339f, 0.74531f }, { -0.0000f, 0.2496f } },
    { 174, { -0.02608f, 0.07339f, 0.71719f }, { 1.0000f, 0.2496f } },
    { 175, { -0.02323f, 0.08646f, 0.74531f }, { -0.0000f, 0.5097f } },
    { 176, { -0.02323f, 0.08646f, 0.71719f }, { 1.0000f, 0.5097f } },
    { 177, { -0.01303f, 0.09510f, 0.74531f }, { -0.0000f, 0.7429f } },
    { 178, { -0.01303f, 0.09510f, 0.71719f }, { 1.0000f, 0.7429f } },
    { 184, { 0.01304f, 0.05021f, 0.74531f }, { -0.0000f, -0.0001f } },
    { 185, { 0.02324f, 0.05887f, 0.71719f }, { 1.0000f, 0.1204f } },
    { 183, { 0.01304f, 0.05021f, 0.71719f }, { 1.0000f, -0.0001f } },
    { 186, { 0.02324f, 0.05887f, 0.74531f }, { -0.0000f, 0.1204f } },
    { 187, { 0.02608f, 0.07339f, 0.71719f }, { 1.0000f, 0.2496f } },
    { 188, { 0.02608f, 0.07339f, 0.74531f }, { -0.0000f, 0.2496f } },
    { 189, { 0.02323f, 0.08646f, 0.71719f }, { 1.0000f, 0.5097f } },
    { 190, { 0.02323f, 0.08646f, 0.74531f }, { -0.0000f, 0.5097f } },
    { 191, { 0.01303f, 0.09510f, 0.71719f }, { 1.0000f, 0.7429f } },
    { 192, { 0.01303f, 0.09510f, 0.74531f }, { -0.0000f, 0.7429f } },
};
static const uint16_t k_ts2_magnum_bore_p0s0[] = {
    162, 0x8000, 160, 162, 0x8001, 0x8000, 160, 0x8002, 158, 160, 0x8000, 0x8002,
    158, 0x8003, 156, 158, 0x8002, 0x8003, 156, 0x8004, 154, 156, 0x8003, 0x8004,
    154, 0x8005, 152, 154, 0x8004, 0x8005, 152, 0x8006, 150, 152, 0x8005, 0x8006,
    150, 0x8007, 148, 150, 0x8006, 0x8007, 148, 0x8008, 146, 148, 0x8007, 0x8008,
    146, 0x8009, 144, 146, 0x8008, 0x8009, 144, 0x800A, 166, 144, 0x8009, 0x800A,
    166, 0x800B, 164, 166, 0x800A, 0x800B, 164, 0x8001, 162, 164, 0x800B, 0x8001,
    0x800C, 0x8000, 0x800D, 0x8000, 0x8001, 0x800D, 0x8001, 0x800E, 0x800D, 0x8001, 0x800B, 0x800E,
    0x800B, 0x800F, 0x800E, 0x800B, 0x800A, 0x800F, 0x800C, 0x8002, 0x8000, 0x800C, 0x8010, 0x8002,
    0x8010, 0x8003, 0x8002, 0x8010, 0x8011, 0x8003, 0x8011, 0x8004, 0x8003, 0x8011, 0x8012, 0x8004,
    0x8012, 0x8005, 0x8004, 0x8012, 0x8013, 0x8005, 0x8013, 0x8006, 0x8005, 0x8013, 0x8014, 0x8006,
    0x8014, 0x8007, 0x8006, 0x8014, 0x8015, 0x8007, 0x8015, 0x8008, 0x8007, 0x8015, 0x8016, 0x8008,
    0x8016, 0x8009, 0x8008, 0x8016, 0x8017, 0x8009, 0x8017, 0x800A, 0x8009, 0x8017, 0x800F, 0x800A,
    0x8018, 0x801A, 0x8019, 0x8018, 0x8019, 0x801B, 0x801B, 0x8019, 0x801C, 0x801B, 0x801C, 0x801D,
    0x801E, 0x801F, 0x8020, 0x801E, 0x8021, 0x801F, 0x8021, 0x8022, 0x801F, 0x8021, 0x8023, 0x8022,
    0x8023, 0x8024, 0x8022, 0x8023, 0x8025, 0x8024, 0x8025, 0x8026, 0x8024, 0x8025, 0x8027, 0x8026,
    0x8028, 0x8029, 0x802A, 0x8028, 0x802B, 0x8029, 0x802B, 0x802C, 0x8029, 0x802B, 0x802D, 0x802C,
    0x802D, 0x802E, 0x802C, 0x802D, 0x802F, 0x802E, 0x802F, 0x8030, 0x802E, 0x802F, 0x8031, 0x8030,
    0x8010, 0x800C, 0x8011, 0x8011, 0x800C, 0x8012, 0x8012, 0x800C, 0x8013, 0x8013, 0x800C, 0x8014,
    0x8014, 0x800C, 0x8015, 0x8015, 0x800C, 0x8016, 0x8016, 0x800C, 0x8017, 0x8017, 0x800C, 0x800F,
    0x800F, 0x800C, 0x800E, 0x800E, 0x800C, 0x800D,
};
/* Luger: the barrel tip has no inner end in the model, so a disc at its mouth;
 * and the open front of the block under the barrel, covered in its own textures. */
static const uint16_t k_ts2_luger_muzzle_p4s0_m3[] = {   /* piece 4 section 0, material 3 run */
    19, 30, 52, 30, 28, 52, 28, 24, 52, 24, 23, 52, 23, 21, 52,
    21, 4, 52, 4, 68, 52, 68, 188, 52, 133, 51, 52, 188, 186, 52,
    131, 133, 52, 92, 94, 52, 94, 96, 52,
};
static const XboxVrGunVertex k_ts2_luger_bore_p5s0_v[] = {   /* black: piece 5 section 0 */
    { 2, { 0.00000f, 0.06060f, 0.24988f }, { 0.0273f, 0.6035f } },
    { 0, { -0.00541f, 0.05974f, 0.24988f }, { 0.0273f, 0.7945f } },
    { 4, { 0.00541f, 0.05974f, 0.24988f }, { 0.0273f, 0.3829f } },
    { 6, { 0.00896f, 0.05520f, 0.24988f }, { 0.0273f, 0.1919f } },
    { 8, { 0.01079f, 0.04982f, 0.24988f }, { 0.0273f, 0.0816f } },
    { 27, { 0.00898f, 0.04444f, 0.24988f }, { 0.0273f, 0.0816f } },
    { 25, { 0.00539f, 0.04084f, 0.24988f }, { 0.0273f, 0.1919f } },
    { 23, { 0.00000f, 0.03999f, 0.24988f }, { 0.0273f, 0.3829f } },
    { 21, { -0.00539f, 0.04084f, 0.24988f }, { 0.0273f, 0.6035f } },
    { 19, { -0.00898f, 0.04444f, 0.24988f }, { 0.0273f, 0.7945f } },
    { 17, { -0.01079f, 0.04982f, 0.24988f }, { 0.0273f, 0.9048f } },
    { 15, { -0.00896f, 0.05520f, 0.24988f }, { 0.0273f, 0.9048f } },
    { 2, { 0.00000f, 0.06060f, 0.23844f }, { 0.0273f, 0.6035f } },
    { 0, { -0.00541f, 0.05974f, 0.23844f }, { 0.0273f, 0.7945f } },
    { 4, { 0.00541f, 0.05974f, 0.23844f }, { 0.0273f, 0.3829f } },
    { 6, { 0.00896f, 0.05520f, 0.23844f }, { 0.0273f, 0.1919f } },
    { 8, { 0.01079f, 0.04982f, 0.23844f }, { 0.0273f, 0.0816f } },
    { 27, { 0.00898f, 0.04444f, 0.23844f }, { 0.0273f, 0.0816f } },
    { 25, { 0.00539f, 0.04084f, 0.23844f }, { 0.0273f, 0.1919f } },
    { 23, { 0.00000f, 0.03999f, 0.23844f }, { 0.0273f, 0.3829f } },
    { 21, { -0.00539f, 0.04084f, 0.23844f }, { 0.0273f, 0.6035f } },
    { 19, { -0.00898f, 0.04444f, 0.23844f }, { 0.0273f, 0.7945f } },
    { 17, { -0.01079f, 0.04982f, 0.23844f }, { 0.0273f, 0.9048f } },
    { 15, { -0.00896f, 0.05520f, 0.23844f }, { 0.0273f, 0.9048f } },
};
static const uint16_t k_ts2_luger_bore_p5s0[] = {
    0, 0x8000, 2, 0, 0x8001, 0x8000, 2, 0x8002, 4, 2, 0x8000, 0x8002,
    4, 0x8003, 6, 4, 0x8002, 0x8003, 6, 0x8004, 8, 6, 0x8003, 0x8004,
    8, 0x8005, 27, 8, 0x8004, 0x8005, 27, 0x8006, 25, 27, 0x8005, 0x8006,
    25, 0x8007, 23, 25, 0x8006, 0x8007, 23, 0x8008, 21, 23, 0x8007, 0x8008,
    21, 0x8009, 19, 21, 0x8008, 0x8009, 19, 0x800A, 17, 19, 0x8009, 0x800A,
    17, 0x800B, 15, 17, 0x800A, 0x800B, 15, 0x8001, 0, 15, 0x800B, 0x8001,
    0x8001, 0x800C, 0x8000, 0x8001, 0x800D, 0x800C, 0x8000, 0x800E, 0x8002, 0x8000, 0x800C, 0x800E,
    0x8002, 0x800F, 0x8003, 0x8002, 0x800E, 0x800F, 0x8003, 0x8010, 0x8004, 0x8003, 0x800F, 0x8010,
    0x8004, 0x8011, 0x8005, 0x8004, 0x8010, 0x8011, 0x8005, 0x8012, 0x8006, 0x8005, 0x8011, 0x8012,
    0x8006, 0x8013, 0x8007, 0x8006, 0x8012, 0x8013, 0x8007, 0x8014, 0x8008, 0x8007, 0x8013, 0x8014,
    0x8008, 0x8015, 0x8009, 0x8008, 0x8014, 0x8015, 0x8009, 0x8016, 0x800A, 0x8009, 0x8015, 0x8016,
    0x800A, 0x8017, 0x800B, 0x800A, 0x8016, 0x8017, 0x800B, 0x800D, 0x8001, 0x800B, 0x8017, 0x800D,
    0x8017, 0x8016, 0x800D, 0x8016, 0x8015, 0x800D, 0x8015, 0x8014, 0x800D, 0x8014, 0x8013, 0x800D,
    0x8013, 0x8012, 0x800D, 0x8012, 0x8011, 0x800D, 0x8011, 0x8010, 0x800D, 0x8010, 0x800F, 0x800D,
    0x800F, 0x800E, 0x800D, 0x800E, 0x800C, 0x800D,
};
/* Silenced Luger: the silencer's missing end face, in its own texture, and a
 * disc in its bore (no inner end in the model). */
static const uint16_t k_ts2_sluger_muzzle_p5s0_m2[] = {   /* piece 5 section 0, material 2 run */
    32, 74, 76, 32, 76, 36, 36, 76, 78, 36, 78, 40, 40, 78, 44,
    44, 78, 80, 44, 80, 48, 48, 80, 82, 48, 82, 52, 52, 82, 60,
    52, 60, 56, 56, 60, 62, 56, 62, 64, 56, 64, 12, 12, 64, 66,
    12, 66, 16, 16, 66, 20, 20, 66, 68, 20, 68, 24, 24, 68, 70,
    24, 70, 28, 28, 70, 72, 28, 72, 74, 28, 74, 32,
};
static const XboxVrGunVertex k_ts2_sluger_bore_p5s0_v[] = {   /* black: piece 5 section 0 */
    { 56, { 0.00812f, 0.04984f, 0.45597f }, { 0.0273f, 0.0816f } },
    { 12, { 0.00628f, 0.05432f, 0.45597f }, { 0.0273f, 0.1919f } },
    { 52, { 0.00627f, 0.04625f, 0.45597f }, { 0.0273f, 0.0816f } },
    { 48, { 0.00359f, 0.04356f, 0.45597f }, { 0.0273f, 0.1919f } },
    { 44, { 0.00000f, 0.04266f, 0.45597f }, { 0.0273f, 0.3829f } },
    { 40, { -0.00359f, 0.04356f, 0.45597f }, { 0.0273f, 0.6035f } },
    { 36, { -0.00627f, 0.04625f, 0.45597f }, { 0.0273f, 0.7945f } },
    { 32, { -0.00812f, 0.04984f, 0.45597f }, { 0.0273f, 0.9048f } },
    { 28, { -0.00628f, 0.05432f, 0.45597f }, { 0.0273f, 0.9048f } },
    { 24, { -0.00360f, 0.05703f, 0.45597f }, { 0.0273f, 0.7945f } },
    { 20, { 0.00000f, 0.05793f, 0.45597f }, { 0.0273f, 0.6035f } },
    { 16, { 0.00360f, 0.05703f, 0.45597f }, { 0.0273f, 0.3829f } },
    { 56, { 0.00812f, 0.04984f, 0.44773f }, { 0.0273f, 0.0816f } },
    { 12, { 0.00628f, 0.05432f, 0.44773f }, { 0.0273f, 0.1919f } },
    { 52, { 0.00627f, 0.04625f, 0.44773f }, { 0.0273f, 0.0816f } },
    { 48, { 0.00359f, 0.04356f, 0.44773f }, { 0.0273f, 0.1919f } },
    { 44, { 0.00000f, 0.04266f, 0.44773f }, { 0.0273f, 0.3829f } },
    { 40, { -0.00359f, 0.04356f, 0.44773f }, { 0.0273f, 0.6035f } },
    { 36, { -0.00627f, 0.04625f, 0.44773f }, { 0.0273f, 0.7945f } },
    { 32, { -0.00812f, 0.04984f, 0.44773f }, { 0.0273f, 0.9048f } },
    { 28, { -0.00628f, 0.05432f, 0.44773f }, { 0.0273f, 0.9048f } },
    { 24, { -0.00360f, 0.05703f, 0.44773f }, { 0.0273f, 0.7945f } },
    { 20, { 0.00000f, 0.05793f, 0.44773f }, { 0.0273f, 0.6035f } },
    { 16, { 0.00360f, 0.05703f, 0.44773f }, { 0.0273f, 0.3829f } },
};
static const uint16_t k_ts2_sluger_bore_p5s0[] = {
    12, 0x8000, 56, 12, 0x8001, 0x8000, 56, 0x8002, 52, 56, 0x8000, 0x8002,
    52, 0x8003, 48, 52, 0x8002, 0x8003, 48, 0x8004, 44, 48, 0x8003, 0x8004,
    44, 0x8005, 40, 44, 0x8004, 0x8005, 40, 0x8006, 36, 40, 0x8005, 0x8006,
    36, 0x8007, 32, 36, 0x8006, 0x8007, 32, 0x8008, 28, 32, 0x8007, 0x8008,
    28, 0x8009, 24, 28, 0x8008, 0x8009, 24, 0x800A, 20, 24, 0x8009, 0x800A,
    20, 0x800B, 16, 20, 0x800A, 0x800B, 16, 0x8001, 12, 16, 0x800B, 0x8001,
    0x8001, 0x800C, 0x8000, 0x8001, 0x800D, 0x800C, 0x8000, 0x800E, 0x8002, 0x8000, 0x800C, 0x800E,
    0x8002, 0x800F, 0x8003, 0x8002, 0x800E, 0x800F, 0x8003, 0x8010, 0x8004, 0x8003, 0x800F, 0x8010,
    0x8004, 0x8011, 0x8005, 0x8004, 0x8010, 0x8011, 0x8005, 0x8012, 0x8006, 0x8005, 0x8011, 0x8012,
    0x8006, 0x8013, 0x8007, 0x8006, 0x8012, 0x8013, 0x8007, 0x8014, 0x8008, 0x8007, 0x8013, 0x8014,
    0x8008, 0x8015, 0x8009, 0x8008, 0x8014, 0x8015, 0x8009, 0x8016, 0x800A, 0x8009, 0x8015, 0x8016,
    0x800A, 0x8017, 0x800B, 0x800A, 0x8016, 0x8017, 0x800B, 0x800D, 0x8001, 0x800B, 0x8017, 0x800D,
    0x8017, 0x8016, 0x800D, 0x8016, 0x8015, 0x800D, 0x8015, 0x8014, 0x800D, 0x8014, 0x8013, 0x800D,
    0x8013, 0x8012, 0x800D, 0x8012, 0x8011, 0x800D, 0x8011, 0x8010, 0x800D, 0x8010, 0x800F, 0x800D,
    0x800F, 0x800E, 0x800D, 0x800E, 0x800C, 0x800D,
};
/* Sniper Rifle: the inside of the muzzle brake to its rear rim (which also
 * closes the forend's open front below the barrel), and the barrel's bore inside it. */
static const XboxVrGunVertex k_ts2_sniper_bore_p0s0_v[] = {   /* black: piece 0 section 0 */
    { 30, { 0.02155f, 0.10082f, 1.65640f }, { 0.1920f, 0.6006f } },
    { 28, { 0.00000f, 0.10514f, 1.65640f }, { 0.1920f, 0.7275f } },
    { 32, { 0.04100f, 0.08902f, 1.65640f }, { 0.1920f, 0.4737f } },
    { 34, { 0.05279f, 0.06956f, 1.65640f }, { 0.1920f, 0.3467f } },
    { 36, { 0.05827f, 0.04802f, 1.65640f }, { 0.1920f, 0.2198f } },
    { 38, { 0.05280f, 0.02539f, 1.65640f }, { 0.1920f, 0.0929f } },
    { 40, { 0.04097f, 0.00705f, 1.65640f }, { 0.1920f, -0.0341f } },
    { 10, { 0.02157f, -0.00589f, 1.65640f }, { 0.1920f, 1.8699f } },
    { 12, { 0.00000f, -0.01022f, 1.65640f }, { 0.1920f, 1.7430f } },
    { 14, { -0.02157f, -0.00589f, 1.65640f }, { 0.1920f, 1.6160f } },
    { 16, { -0.04097f, 0.00705f, 1.65640f }, { 0.1920f, 1.4891f } },
    { 18, { -0.05280f, 0.02539f, 1.65640f }, { 0.1920f, 1.3622f } },
    { 20, { -0.05827f, 0.04802f, 1.65640f }, { 0.1920f, 1.2353f } },
    { 22, { -0.05279f, 0.06956f, 1.65640f }, { 0.1920f, 1.1083f } },
    { 24, { -0.04100f, 0.08902f, 1.65640f }, { 0.1920f, 0.9814f } },
    { 26, { -0.02155f, 0.10082f, 1.65640f }, { 0.1920f, 0.8545f } },
    { 29, { 0.00000f, 0.10514f, 1.37578f }, { 0.6827f, 0.7275f } },
    { 31, { 0.02155f, 0.10082f, 1.37578f }, { 0.6827f, 0.6006f } },
    { 33, { 0.04100f, 0.08902f, 1.37578f }, { 0.6827f, 0.4737f } },
    { 35, { 0.05279f, 0.06956f, 1.37578f }, { 0.6827f, 0.3467f } },
    { 37, { 0.05827f, 0.04802f, 1.37578f }, { 0.6827f, 0.2198f } },
    { 39, { 0.05280f, 0.02539f, 1.37578f }, { 0.6827f, 0.0929f } },
    { 41, { 0.04097f, 0.00705f, 1.37578f }, { 0.6827f, -0.0341f } },
    { 43, { 0.02157f, -0.00589f, 1.37578f }, { 0.6827f, -0.1610f } },
    { 27, { -0.02155f, 0.10082f, 1.37578f }, { 0.6827f, 0.8545f } },
    { 25, { -0.04100f, 0.08902f, 1.37578f }, { 0.6827f, 0.9814f } },
    { 23, { -0.05279f, 0.06956f, 1.37578f }, { 0.6827f, 1.1083f } },
    { 21, { -0.05827f, 0.04802f, 1.37578f }, { 0.6827f, 1.2353f } },
    { 19, { -0.05280f, 0.02539f, 1.37578f }, { 0.6827f, 1.3622f } },
    { 17, { -0.04097f, 0.00705f, 1.37578f }, { 0.6827f, 1.4891f } },
    { 15, { -0.02157f, -0.00589f, 1.37578f }, { 0.6827f, 1.6160f } },
    { 13, { 0.00000f, -0.01022f, 1.37578f }, { 0.6827f, 1.7430f } },
    { 590, { 0.01850f, -0.01511f, 1.29961f }, { 0.7857f, 1.0000f } },
    { 577, { 0.01897f, -0.05015f, 1.29961f }, { 0.0330f, 0.9857f } },
    { 586, { 0.01826f, 0.09957f, 1.29961f }, { 0.0330f, 0.8159f } },
    { 633, { 0.01864f, 0.11820f, 1.29961f }, { 0.0330f, 0.9857f } },
    { 628, { -0.01864f, 0.11820f, 1.29961f }, { 0.0330f, 1.1610f } },
    { 638, { -0.01826f, 0.09957f, 1.29961f }, { 0.0330f, 1.0948f } },
    { 607, { -0.02777f, 0.07063f, 1.29961f }, { 0.0330f, 0.3056f } },
    { 605, { -0.02801f, 0.02104f, 1.29961f }, { 0.0330f, 0.5837f } },
    { 603, { -0.01850f, -0.01511f, 1.29961f }, { 0.0330f, 1.0948f } },
    { 611, { -0.01897f, -0.05015f, 1.29961f }, { 0.7788f, 0.0045f } },
    { 582, { 0.02801f, 0.02104f, 1.29961f }, { 0.0330f, 0.3471f } },
    { 584, { 0.02777f, 0.07063f, 1.29961f }, { 0.0330f, 0.0278f } },
    { 416, { 0.01402f, 0.06636f, 1.40248f }, { -0.4429f, 1.6005f } },
    { 414, { 0.00646f, 0.06955f, 1.40248f }, { -0.4428f, 1.7640f } },
    { 418, { 0.02049f, 0.05880f, 1.40248f }, { -0.4430f, 1.4082f } },
    { 420, { 0.02262f, 0.05125f, 1.40248f }, { -0.4429f, 1.2164f } },
    { 422, { 0.02266f, 0.04154f, 1.40248f }, { -0.4428f, 1.0544f } },
    { 424, { 0.01831f, 0.03402f, 1.40248f }, { -0.4427f, 0.9468f } },
    { 426, { 0.01187f, 0.02752f, 1.40248f }, { -0.4426f, 0.9100f } },
    { 428, { 0.00324f, 0.02426f, 1.40248f }, { -0.4424f, 0.9495f } },
    { 430, { -0.00647f, 0.02537f, 1.40248f }, { -0.4423f, 1.0595f } },
    { 400, { -0.01400f, 0.02972f, 1.40248f }, { -0.4422f, 1.2230f } },
    { 402, { -0.02051f, 0.03614f, 1.40248f }, { -0.4422f, 1.4153f } },
    { 404, { -0.02261f, 0.04479f, 1.40248f }, { -0.4422f, 1.6070f } },
    { 406, { -0.02265f, 0.05341f, 1.40248f }, { -0.4423f, 1.7690f } },
    { 408, { -0.01833f, 0.06204f, 1.40248f }, { -0.4424f, 1.8766f } },
    { 410, { -0.01185f, 0.06741f, 1.40248f }, { -0.4426f, 1.9135f } },
    { 412, { -0.00323f, 0.07066f, 1.40248f }, { -0.4427f, 1.8739f } },
    { 415, { 0.00646f, 0.06955f, -0.01758f }, { 0.4844f, 1.7584f } },
    { 413, { -0.00323f, 0.07066f, -0.01758f }, { 0.4845f, 1.8684f } },
    { 411, { -0.01185f, 0.06741f, -0.01758f }, { 0.4846f, 1.9079f } },
    { 409, { -0.01833f, 0.06204f, -0.01758f }, { 0.4848f, 1.8711f } },
    { 407, { -0.02265f, 0.05341f, -0.01758f }, { 0.4849f, 1.7635f } },
    { 405, { -0.02261f, 0.04479f, -0.01758f }, { 0.4850f, 1.6015f } },
    { 403, { -0.02051f, 0.03614f, -0.01758f }, { 0.4850f, 1.4097f } },
    { 401, { -0.01400f, 0.02972f, -0.01758f }, { 0.4850f, 1.2174f } },
    { 417, { 0.01402f, 0.06636f, -0.01758f }, { 0.4843f, 1.5949f } },
    { 419, { 0.02049f, 0.05880f, -0.01758f }, { 0.4843f, 1.4026f } },
    { 421, { 0.02262f, 0.05125f, -0.01758f }, { 0.4843f, 1.2109f } },
    { 423, { 0.02266f, 0.04154f, -0.01758f }, { 0.4844f, 1.0489f } },
    { 425, { 0.01831f, 0.03402f, -0.01758f }, { 0.4845f, 0.9413f } },
    { 427, { 0.01187f, 0.02752f, -0.01758f }, { 0.4846f, 0.9044f } },
    { 429, { 0.00324f, 0.02426f, -0.01758f }, { 0.4848f, 0.9440f } },
    { 431, { -0.00647f, 0.02537f, -0.01758f }, { 0.4849f, 1.0539f } },
};
static const uint16_t k_ts2_sniper_bore_p0s0[] = {
    28, 0x8000, 30, 28, 0x8001, 0x8000, 30, 0x8002, 32, 30, 0x8000, 0x8002,
    32, 0x8003, 34, 32, 0x8002, 0x8003, 34, 0x8004, 36, 34, 0x8003, 0x8004,
    36, 0x8005, 38, 36, 0x8004, 0x8005, 38, 0x8006, 40, 38, 0x8005, 0x8006,
    40, 0x8007, 10, 40, 0x8006, 0x8007, 10, 0x8008, 12, 10, 0x8007, 0x8008,
    12, 0x8009, 14, 12, 0x8008, 0x8009, 14, 0x800A, 16, 14, 0x8009, 0x800A,
    16, 0x800B, 18, 16, 0x800A, 0x800B, 18, 0x800C, 20, 18, 0x800B, 0x800C,
    20, 0x800D, 22, 20, 0x800C, 0x800D, 22, 0x800E, 24, 22, 0x800D, 0x800E,
    24, 0x800F, 26, 24, 0x800E, 0x800F, 26, 0x8001, 28, 26, 0x800F, 0x8001,
    0x8001, 0x8010, 0x8000, 0x8010, 0x8011, 0x8000, 0x8011, 0x8002, 0x8000, 0x8011, 0x8012, 0x8002,
    0x8012, 0x8003, 0x8002, 0x8012, 0x8013, 0x8003, 0x8013, 0x8004, 0x8003, 0x8013, 0x8014, 0x8004,
    0x8014, 0x8005, 0x8004, 0x8014, 0x8015, 0x8005, 0x8015, 0x8006, 0x8005, 0x8015, 0x8016, 0x8006,
    0x8016, 0x8007, 0x8006, 0x8016, 0x8017, 0x8007, 0x8001, 0x8018, 0x8010, 0x8001, 0x800F, 0x8018,
    0x800F, 0x8019, 0x8018, 0x800F, 0x800E, 0x8019, 0x800E, 0x801A, 0x8019, 0x800E, 0x800D, 0x801A,
    0x800D, 0x801B, 0x801A, 0x800D, 0x800C, 0x801B, 0x800C, 0x801C, 0x801B, 0x800C, 0x800B, 0x801C,
    0x800B, 0x801D, 0x801C, 0x800B, 0x800A, 0x801D, 0x800A, 0x801E, 0x801D, 0x800A, 0x8009, 0x801E,
    0x8009, 0x801F, 0x801E, 0x8009, 0x8008, 0x801F, 0x8008, 0x8017, 0x801F, 0x8008, 0x8007, 0x8017,
    0x8020, 0x8021, 0x8022, 0x8022, 0x8021, 0x8023, 0x8023, 0x8024, 0x8021, 0x8024, 0x8025, 0x8021,
    0x8025, 0x8026, 0x8021, 0x8026, 0x8027, 0x8021, 0x8027, 0x8028, 0x8021, 0x8028, 0x8029, 0x8021,
    0x8020, 0x802A, 0x8022, 0x802A, 0x802B, 0x8022, 414, 0x802C, 416, 414, 0x802D, 0x802C,
    416, 0x802E, 418, 416, 0x802C, 0x802E, 418, 0x802F, 420, 418, 0x802E, 0x802F,
    420, 0x8030, 422, 420, 0x802F, 0x8030, 422, 0x8031, 424, 422, 0x8030, 0x8031,
    424, 0x8032, 426, 424, 0x8031, 0x8032, 426, 0x8033, 428, 426, 0x8032, 0x8033,
    428, 0x8034, 430, 428, 0x8033, 0x8034, 430, 0x8035, 400, 430, 0x8034, 0x8035,
    400, 0x8036, 402, 400, 0x8035, 0x8036, 402, 0x8037, 404, 402, 0x8036, 0x8037,
    404, 0x8038, 406, 404, 0x8037, 0x8038, 406, 0x8039, 408, 406, 0x8038, 0x8039,
    408, 0x803A, 410, 408, 0x8039, 0x803A, 410, 0x803B, 412, 410, 0x803A, 0x803B,
    412, 0x802D, 414, 412, 0x803B, 0x802D, 0x802C, 0x802D, 0x803C, 0x802D, 0x803D, 0x803C,
    0x802D, 0x803B, 0x803D, 0x803B, 0x803E, 0x803D, 0x803B, 0x803A, 0x803E, 0x803A, 0x803F, 0x803E,
    0x803A, 0x8039, 0x803F, 0x8039, 0x8040, 0x803F, 0x8039, 0x8038, 0x8040, 0x8038, 0x8041, 0x8040,
    0x8038, 0x8037, 0x8041, 0x8037, 0x8042, 0x8041, 0x8037, 0x8036, 0x8042, 0x8036, 0x8043, 0x8042,
    0x803C, 0x8044, 0x802C, 0x8044, 0x802E, 0x802C, 0x8044, 0x8045, 0x802E, 0x8045, 0x802F, 0x802E,
    0x8045, 0x8046, 0x802F, 0x8046, 0x8030, 0x802F, 0x8046, 0x8047, 0x8030, 0x8047, 0x8031, 0x8030,
    0x8047, 0x8048, 0x8031, 0x8048, 0x8032, 0x8031, 0x8048, 0x8049, 0x8032, 0x8049, 0x8033, 0x8032,
    0x8049, 0x804A, 0x8033, 0x804A, 0x8034, 0x8033, 0x804A, 0x804B, 0x8034, 0x804B, 0x8035, 0x8034,
    0x804B, 0x8043, 0x8035, 0x8043, 0x8036, 0x8035, 0x8044, 0x803C, 0x8045, 0x8045, 0x803C, 0x8046,
    0x8046, 0x803C, 0x8047, 0x8047, 0x803C, 0x8048, 0x8048, 0x803C, 0x8049, 0x8049, 0x803C, 0x804A,
    0x804A, 0x803C, 0x804B, 0x804B, 0x803C, 0x8043, 0x8043, 0x803C, 0x8042, 0x8042, 0x803C, 0x8041,
    0x8041, 0x803C, 0x8040, 0x8040, 0x803C, 0x803F, 0x803F, 0x803C, 0x803E, 0x803E, 0x803C, 0x803D,
};
/* SBP90: the muzzle, to its inner end 60 mm in (the flash hider's slots stay). */
static const XboxVrGunVertex k_ts2_sbp90_bore_p0s0_v[] = {   /* black: piece 0 section 0 */
    { 551, { -0.01723f, 0.00749f, 0.46857f }, { 0.6955f, 0.9416f } },
    { 553, { -0.00860f, 0.00535f, 0.46857f }, { 0.6955f, 1.0266f } },
    { 549, { -0.02298f, 0.01324f, 0.46857f }, { 0.6955f, 0.8569f } },
    { 547, { -0.02512f, 0.02186f, 0.46857f }, { 0.6954f, 0.7728f } },
    { 545, { -0.02296f, 0.02976f, 0.46857f }, { 0.6954f, 0.6893f } },
    { 543, { -0.01724f, 0.03626f, 0.46857f }, { 0.6953f, 0.6064f } },
    { 541, { -0.00860f, 0.03840f, 0.46857f }, { 0.6953f, 0.5238f } },
    { 539, { -0.00070f, 0.03624f, 0.46857f }, { 0.6953f, 0.4412f } },
    { 537, { 0.00577f, 0.02977f, 0.46857f }, { 0.6954f, 0.3583f } },
    { 535, { 0.00793f, 0.02186f, 0.46857f }, { 0.6954f, 0.2748f } },
    { 557, { 0.00579f, 0.01323f, 0.46857f }, { 0.6955f, 1.1907f } },
    { 555, { -0.00071f, 0.00751f, 0.46857f }, { 0.6955f, 1.1060f } },
    { 550, { -0.01726f, 0.00672f, 0.43906f }, { 0.2017f, 0.9428f } },
    { 552, { -0.00860f, 0.00457f, 0.43906f }, { 0.2017f, 1.0266f } },
    { 554, { -0.00068f, 0.00674f, 0.43906f }, { 0.2017f, 1.1048f } },
    { 556, { 0.00579f, 0.01323f, 0.43906f }, { 0.2017f, 1.1886f } },
    { 548, { -0.02298f, 0.01324f, 0.43906f }, { 0.2017f, 0.8590f } },
    { 546, { -0.02512f, 0.02115f, 0.43906f }, { 0.2018f, 0.7751f } },
    { 544, { -0.02296f, 0.02976f, 0.43906f }, { 0.2019f, 0.6913f } },
    { 542, { -0.01721f, 0.03549f, 0.43906f }, { 0.2019f, 0.6076f } },
    { 540, { -0.00860f, 0.03762f, 0.43906f }, { 0.2019f, 0.5238f } },
    { 538, { -0.00073f, 0.03547f, 0.43906f }, { 0.2019f, 0.4400f } },
    { 536, { 0.00577f, 0.02977f, 0.43906f }, { 0.2019f, 0.3562f } },
    { 534, { 0.00794f, 0.02115f, 0.43906f }, { 0.2018f, 0.2724f } },
    { 436, { 0.00577f, 0.02977f, 0.40859f }, { 0.3217f, 0.3538f } },
    { 434, { -0.00073f, 0.03547f, 0.40859f }, { 0.3217f, 0.4370f } },
    { 438, { 0.00794f, 0.02115f, 0.40859f }, { 0.3216f, 0.2705f } },
    { 432, { -0.00860f, 0.03762f, 0.40859f }, { 0.3217f, 0.5202f } },
    { 430, { -0.01721f, 0.03549f, 0.40859f }, { 0.3217f, 0.6035f } },
    { 428, { -0.02296f, 0.02976f, 0.40859f }, { 0.3217f, 0.6867f } },
    { 426, { -0.02512f, 0.02115f, 0.40859f }, { 0.3216f, 0.7699f } },
    { 424, { -0.02298f, 0.01324f, 0.40859f }, { 0.3216f, 0.8531f } },
    { 422, { -0.01726f, 0.00672f, 0.40859f }, { 0.3216f, 0.9363f } },
    { 420, { -0.00860f, 0.00457f, 0.40859f }, { 0.3216f, 1.0195f } },
    { 442, { -0.00068f, 0.00674f, 0.40859f }, { 0.3216f, 0.1042f } },
    { 440, { 0.00579f, 0.01323f, 0.40859f }, { 0.3216f, 0.1873f } },
};
static const uint16_t k_ts2_sbp90_bore_p0s0[] = {
    553, 0x8000, 551, 553, 0x8001, 0x8000, 551, 0x8002, 549, 551, 0x8000, 0x8002,
    549, 0x8003, 547, 549, 0x8002, 0x8003, 547, 0x8004, 545, 547, 0x8003, 0x8004,
    545, 0x8005, 543, 545, 0x8004, 0x8005, 543, 0x8006, 541, 543, 0x8005, 0x8006,
    541, 0x8007, 539, 541, 0x8006, 0x8007, 539, 0x8008, 537, 539, 0x8007, 0x8008,
    537, 0x8009, 535, 537, 0x8008, 0x8009, 535, 0x800A, 557, 535, 0x8009, 0x800A,
    557, 0x800B, 555, 557, 0x800A, 0x800B, 555, 0x8001, 553, 555, 0x800B, 0x8001,
    0x800C, 0x8000, 0x800D, 0x8000, 0x8001, 0x800D, 0x8001, 0x800E, 0x800D, 0x8001, 0x800B, 0x800E,
    0x800B, 0x800F, 0x800E, 0x800B, 0x800A, 0x800F, 0x800C, 0x8002, 0x8000, 0x800C, 0x8010, 0x8002,
    0x8010, 0x8003, 0x8002, 0x8010, 0x8011, 0x8003, 0x8011, 0x8004, 0x8003, 0x8011, 0x8012, 0x8004,
    0x8012, 0x8005, 0x8004, 0x8012, 0x8013, 0x8005, 0x8013, 0x8006, 0x8005, 0x8013, 0x8014, 0x8006,
    0x8014, 0x8007, 0x8006, 0x8014, 0x8015, 0x8007, 0x8015, 0x8008, 0x8007, 0x8015, 0x8016, 0x8008,
    0x8016, 0x8009, 0x8008, 0x8016, 0x8017, 0x8009, 0x8017, 0x800A, 0x8009, 0x8017, 0x800F, 0x800A,
    0x8018, 0x8019, 0x801A, 0x8019, 0x801B, 0x801A, 0x801B, 0x801C, 0x801A, 0x801C, 0x801D, 0x801A,
    0x801D, 0x801E, 0x801A, 0x801E, 0x801F, 0x801A, 0x801F, 0x8020, 0x801A, 0x8020, 0x8021, 0x801A,
    0x8021, 0x8022, 0x801A, 0x8022, 0x8023, 0x801A,
};
/* Lasergun: the bore, the length of the gun, and the missing end face round it. */
static const uint16_t k_ts2_laser_muzzle_p0s0_m2[] = {   /* piece 0 section 0, material 2 run */
    98, 18, 20, 98, 20, 22, 98, 22, 24, 98, 24, 108, 108, 24, 2,
    108, 2, 4, 108, 4, 106, 106, 4, 6, 106, 6, 104, 104, 6, 8,
    104, 8, 10, 104, 10, 12, 104, 12, 102, 102, 12, 14, 102, 14, 100,
    100, 14, 16, 100, 16, 18, 100, 18, 98,
};
static const XboxVrGunVertex k_ts2_laser_bore_p0s0_v[] = {   /* black: piece 0 section 0 */
    { 100, { -0.01876f, 0.06442f, 0.79149f }, { 1.0126f, 1.1553f } },
    { 98, { -0.00989f, 0.04761f, 0.79149f }, { 0.8836f, 1.1553f } },
    { 102, { -0.00988f, 0.08023f, 0.79149f }, { 0.8836f, 1.1553f } },
    { 104, { 0.00988f, 0.08023f, 0.79149f }, { 0.6255f, 1.1553f } },
    { 106, { 0.01876f, 0.06442f, 0.79149f }, { 0.4965f, 1.1553f } },
    { 108, { 0.00989f, 0.04761f, 0.79149f }, { 0.6255f, 1.1553f } },
    { 99, { -0.00989f, 0.04761f, -0.04082f }, { 0.8836f, 0.3701f } },
    { 109, { 0.00989f, 0.04761f, -0.04082f }, { 0.6255f, 0.3701f } },
    { 107, { 0.01876f, 0.06442f, -0.04082f }, { 0.4965f, 0.3701f } },
    { 105, { 0.00988f, 0.08023f, -0.04082f }, { 0.6255f, 0.3701f } },
    { 103, { -0.00988f, 0.08023f, -0.04082f }, { 0.8836f, 0.3701f } },
    { 101, { -0.01876f, 0.06442f, -0.04082f }, { 1.0126f, 0.3701f } },
};
static const uint16_t k_ts2_laser_bore_p0s0[] = {
    98, 0x8000, 100, 98, 0x8001, 0x8000, 100, 0x8002, 102, 100, 0x8000, 0x8002,
    102, 0x8003, 104, 102, 0x8002, 0x8003, 104, 0x8004, 106, 104, 0x8003, 0x8004,
    106, 0x8005, 108, 106, 0x8004, 0x8005, 108, 0x8001, 98, 108, 0x8005, 0x8001,
    0x8000, 0x8001, 0x8006, 0x8001, 0x8007, 0x8006, 0x8001, 0x8005, 0x8007, 0x8005, 0x8008, 0x8007,
    0x8005, 0x8004, 0x8008, 0x8004, 0x8009, 0x8008, 0x8004, 0x8003, 0x8009, 0x8003, 0x800A, 0x8009,
    0x8003, 0x8002, 0x800A, 0x8002, 0x800B, 0x800A, 0x8002, 0x8000, 0x800B, 0x8000, 0x8006, 0x800B,
    0x800B, 0x8006, 0x800A, 0x800A, 0x8006, 0x8009, 0x8009, 0x8006, 0x8008, 0x8008, 0x8006, 0x8007,
};
/* Shotgun: each barrel's missing end face, and a disc in each bore (no inner
 * end in the model). */
static const uint16_t k_ts2_shotgun_muzzle_p3s0_m2[] = {   /* piece 3 section 0, material 2 run */
    179, 77, 177, 177, 77, 79, 177, 79, 81, 177, 81, 175, 175, 81, 83,
    175, 83, 173, 173, 83, 85, 173, 85, 171, 171, 85, 169, 169, 85, 87,
    169, 87, 89, 169, 89, 167, 167, 89, 91, 167, 91, 165, 165, 91, 163,
    163, 91, 93, 163, 93, 161, 161, 93, 95, 161, 95, 159, 159, 95, 97,
    159, 97, 99, 159, 99, 157, 157, 99, 155, 155, 99, 101, 155, 101, 185,
    185, 101, 103, 185, 103, 183, 183, 103, 105, 183, 105, 107, 183, 107, 181,
    181, 107, 77, 181, 77, 179, 251, 43, 249, 249, 43, 45, 249, 45, 247,
    247, 45, 47, 247, 47, 49, 247, 49, 245, 245, 49, 243, 243, 49, 51,
    243, 51, 241, 241, 51, 53, 241, 53, 239, 239, 53, 55, 239, 55, 57,
    239, 57, 237, 237, 57, 235, 235, 57, 59, 235, 59, 233, 233, 59, 61,
    233, 61, 63, 233, 63, 231, 231, 63, 65, 231, 65, 229, 229, 65, 67,
    229, 67, 227, 227, 67, 257, 257, 67, 69, 257, 69, 71, 257, 71, 255,
    255, 71, 73, 255, 73, 253, 253, 73, 43, 253, 43, 251,
};
static const XboxVrGunVertex k_ts2_shotgun_bore_p3s0_v[] = {   /* black: piece 3 section 0 */
    { 171, { -0.03029f, 0.01251f, 0.60134f }, { -0.4564f, 0.5312f } },
    { 173, { -0.03838f, 0.01335f, 0.60134f }, { -0.4564f, 0.5938f } },
    { 169, { -0.02310f, 0.01337f, 0.60134f }, { -0.4564f, 0.4688f } },
    { 167, { -0.01590f, 0.01785f, 0.60134f }, { -0.4564f, 0.4062f } },
    { 165, { -0.01141f, 0.02505f, 0.60134f }, { -0.4564f, 0.3438f } },
    { 163, { -0.01056f, 0.03224f, 0.60134f }, { -0.4564f, 0.2812f } },
    { 161, { -0.01140f, 0.04034f, 0.60134f }, { -0.4564f, 0.2188f } },
    { 159, { -0.01591f, 0.04662f, 0.60134f }, { -0.4564f, 0.1562f } },
    { 157, { -0.02311f, 0.05109f, 0.60134f }, { -0.4564f, 0.0938f } },
    { 155, { -0.03029f, 0.05292f, 0.60134f }, { -0.4564f, 0.0312f } },
    { 185, { -0.03837f, 0.05111f, 0.60134f }, { -0.4564f, 0.9688f } },
    { 183, { -0.04465f, 0.04660f, 0.60134f }, { -0.4564f, 0.9062f } },
    { 181, { -0.04915f, 0.04033f, 0.60134f }, { -0.4564f, 0.8438f } },
    { 179, { -0.05097f, 0.03224f, 0.60134f }, { -0.4564f, 0.7812f } },
    { 177, { -0.04914f, 0.02506f, 0.60134f }, { -0.4564f, 0.7188f } },
    { 175, { -0.04466f, 0.01787f, 0.60134f }, { -0.4564f, 0.6562f } },
    { 171, { -0.03029f, 0.01251f, 0.57948f }, { -0.4564f, 0.5312f } },
    { 173, { -0.03838f, 0.01335f, 0.57948f }, { -0.4564f, 0.5938f } },
    { 169, { -0.02310f, 0.01337f, 0.57948f }, { -0.4564f, 0.4688f } },
    { 167, { -0.01590f, 0.01785f, 0.57948f }, { -0.4564f, 0.4062f } },
    { 165, { -0.01141f, 0.02505f, 0.57948f }, { -0.4564f, 0.3438f } },
    { 163, { -0.01056f, 0.03224f, 0.57948f }, { -0.4564f, 0.2812f } },
    { 161, { -0.01140f, 0.04034f, 0.57948f }, { -0.4564f, 0.2188f } },
    { 159, { -0.01591f, 0.04662f, 0.57948f }, { -0.4564f, 0.1562f } },
    { 157, { -0.02311f, 0.05109f, 0.57948f }, { -0.4564f, 0.0938f } },
    { 155, { -0.03029f, 0.05292f, 0.57948f }, { -0.4564f, 0.0312f } },
    { 185, { -0.03837f, 0.05111f, 0.57948f }, { -0.4564f, 0.9688f } },
    { 183, { -0.04465f, 0.04660f, 0.57948f }, { -0.4564f, 0.9062f } },
    { 181, { -0.04915f, 0.04033f, 0.57948f }, { -0.4564f, 0.8438f } },
    { 179, { -0.05097f, 0.03224f, 0.57948f }, { -0.4564f, 0.7812f } },
    { 177, { -0.04914f, 0.02506f, 0.57948f }, { -0.4564f, 0.7188f } },
    { 175, { -0.04466f, 0.01787f, 0.57948f }, { -0.4564f, 0.6562f } },
    { 243, { 0.03029f, 0.01251f, 0.60134f }, { -0.4564f, 0.5312f } },
    { 245, { 0.02310f, 0.01337f, 0.60134f }, { -0.4564f, 0.5938f } },
    { 241, { 0.03838f, 0.01335f, 0.60134f }, { -0.4564f, 0.4688f } },
    { 239, { 0.04466f, 0.01787f, 0.60134f }, { -0.4564f, 0.4062f } },
    { 237, { 0.04914f, 0.02506f, 0.60134f }, { -0.4564f, 0.3438f } },
    { 235, { 0.05097f, 0.03224f, 0.60134f }, { -0.4564f, 0.2812f } },
    { 233, { 0.04915f, 0.04033f, 0.60134f }, { -0.4564f, 0.2188f } },
    { 231, { 0.04465f, 0.04660f, 0.60134f }, { -0.4564f, 0.1562f } },
    { 229, { 0.03837f, 0.05111f, 0.60134f }, { -0.4564f, 0.0938f } },
    { 227, { 0.03029f, 0.05292f, 0.60134f }, { -0.4564f, 0.0312f } },
    { 257, { 0.02311f, 0.05109f, 0.60134f }, { -0.4564f, 0.9688f } },
    { 255, { 0.01591f, 0.04662f, 0.60134f }, { -0.4564f, 0.9062f } },
    { 253, { 0.01140f, 0.04034f, 0.60134f }, { -0.4564f, 0.8438f } },
    { 251, { 0.01056f, 0.03224f, 0.60134f }, { -0.4564f, 0.7812f } },
    { 249, { 0.01141f, 0.02505f, 0.60134f }, { -0.4564f, 0.7188f } },
    { 247, { 0.01590f, 0.01785f, 0.60134f }, { -0.4564f, 0.6562f } },
    { 243, { 0.03029f, 0.01251f, 0.57948f }, { -0.4564f, 0.5312f } },
    { 245, { 0.02310f, 0.01337f, 0.57948f }, { -0.4564f, 0.5938f } },
    { 241, { 0.03838f, 0.01335f, 0.57948f }, { -0.4564f, 0.4688f } },
    { 239, { 0.04466f, 0.01787f, 0.57948f }, { -0.4564f, 0.4062f } },
    { 237, { 0.04914f, 0.02506f, 0.57948f }, { -0.4564f, 0.3438f } },
    { 235, { 0.05097f, 0.03224f, 0.57948f }, { -0.4564f, 0.2812f } },
    { 233, { 0.04915f, 0.04033f, 0.57948f }, { -0.4564f, 0.2188f } },
    { 231, { 0.04465f, 0.04660f, 0.57948f }, { -0.4564f, 0.1562f } },
    { 229, { 0.03837f, 0.05111f, 0.57948f }, { -0.4564f, 0.0938f } },
    { 227, { 0.03029f, 0.05292f, 0.57948f }, { -0.4564f, 0.0312f } },
    { 257, { 0.02311f, 0.05109f, 0.57948f }, { -0.4564f, 0.9688f } },
    { 255, { 0.01591f, 0.04662f, 0.57948f }, { -0.4564f, 0.9062f } },
    { 253, { 0.01140f, 0.04034f, 0.57948f }, { -0.4564f, 0.8438f } },
    { 251, { 0.01056f, 0.03224f, 0.57948f }, { -0.4564f, 0.7812f } },
    { 249, { 0.01141f, 0.02505f, 0.57948f }, { -0.4564f, 0.7188f } },
    { 247, { 0.01590f, 0.01785f, 0.57948f }, { -0.4564f, 0.6562f } },
};
static const uint16_t k_ts2_shotgun_bore_p3s0[] = {
    173, 171, 0x8000, 173, 0x8000, 0x8001, 171, 169, 0x8002, 171, 0x8002, 0x8000,
    169, 167, 0x8003, 169, 0x8003, 0x8002, 167, 165, 0x8004, 167, 0x8004, 0x8003,
    165, 163, 0x8005, 165, 0x8005, 0x8004, 163, 161, 0x8006, 163, 0x8006, 0x8005,
    161, 159, 0x8007, 161, 0x8007, 0x8006, 159, 157, 0x8008, 159, 0x8008, 0x8007,
    157, 155, 0x8009, 157, 0x8009, 0x8008, 155, 185, 0x800A, 155, 0x800A, 0x8009,
    185, 183, 0x800B, 185, 0x800B, 0x800A, 183, 181, 0x800C, 183, 0x800C, 0x800B,
    181, 179, 0x800D, 181, 0x800D, 0x800C, 179, 177, 0x800E, 179, 0x800E, 0x800D,
    177, 175, 0x800F, 177, 0x800F, 0x800E, 175, 173, 0x8001, 175, 0x8001, 0x800F,
    0x8001, 0x8000, 0x8010, 0x8001, 0x8010, 0x8011, 0x8000, 0x8002, 0x8012, 0x8000, 0x8012, 0x8010,
    0x8002, 0x8003, 0x8013, 0x8002, 0x8013, 0x8012, 0x8003, 0x8004, 0x8014, 0x8003, 0x8014, 0x8013,
    0x8004, 0x8005, 0x8015, 0x8004, 0x8015, 0x8014, 0x8005, 0x8006, 0x8016, 0x8005, 0x8016, 0x8015,
    0x8006, 0x8007, 0x8017, 0x8006, 0x8017, 0x8016, 0x8007, 0x8008, 0x8018, 0x8007, 0x8018, 0x8017,
    0x8008, 0x8009, 0x8019, 0x8008, 0x8019, 0x8018, 0x8009, 0x800A, 0x801A, 0x8009, 0x801A, 0x8019,
    0x800A, 0x800B, 0x801B, 0x800A, 0x801B, 0x801A, 0x800B, 0x800C, 0x801C, 0x800B, 0x801C, 0x801B,
    0x800C, 0x800D, 0x801D, 0x800C, 0x801D, 0x801C, 0x800D, 0x800E, 0x801E, 0x800D, 0x801E, 0x801D,
    0x800E, 0x800F, 0x801F, 0x800E, 0x801F, 0x801E, 0x800F, 0x8001, 0x8011, 0x800F, 0x8011, 0x801F,
    0x801F, 0x8011, 0x801E, 0x801E, 0x8011, 0x801D, 0x801D, 0x8011, 0x801C, 0x801C, 0x8011, 0x801B,
    0x801B, 0x8011, 0x801A, 0x801A, 0x8011, 0x8019, 0x8019, 0x8011, 0x8018, 0x8018, 0x8011, 0x8017,
    0x8017, 0x8011, 0x8016, 0x8016, 0x8011, 0x8015, 0x8015, 0x8011, 0x8014, 0x8014, 0x8011, 0x8013,
    0x8013, 0x8011, 0x8012, 0x8012, 0x8011, 0x8010, 245, 243, 0x8020, 245, 0x8020, 0x8021,
    243, 241, 0x8022, 243, 0x8022, 0x8020, 241, 239, 0x8023, 241, 0x8023, 0x8022,
    239, 237, 0x8024, 239, 0x8024, 0x8023, 237, 235, 0x8025, 237, 0x8025, 0x8024,
    235, 233, 0x8026, 235, 0x8026, 0x8025, 233, 231, 0x8027, 233, 0x8027, 0x8026,
    231, 229, 0x8028, 231, 0x8028, 0x8027, 229, 227, 0x8029, 229, 0x8029, 0x8028,
    227, 257, 0x802A, 227, 0x802A, 0x8029, 257, 255, 0x802B, 257, 0x802B, 0x802A,
    255, 253, 0x802C, 255, 0x802C, 0x802B, 253, 251, 0x802D, 253, 0x802D, 0x802C,
    251, 249, 0x802E, 251, 0x802E, 0x802D, 249, 247, 0x802F, 249, 0x802F, 0x802E,
    247, 245, 0x8021, 247, 0x8021, 0x802F, 0x8021, 0x8020, 0x8030, 0x8021, 0x8030, 0x8031,
    0x8020, 0x8022, 0x8032, 0x8020, 0x8032, 0x8030, 0x8022, 0x8023, 0x8033, 0x8022, 0x8033, 0x8032,
    0x8023, 0x8024, 0x8034, 0x8023, 0x8034, 0x8033, 0x8024, 0x8025, 0x8035, 0x8024, 0x8035, 0x8034,
    0x8025, 0x8026, 0x8036, 0x8025, 0x8036, 0x8035, 0x8026, 0x8027, 0x8037, 0x8026, 0x8037, 0x8036,
    0x8027, 0x8028, 0x8038, 0x8027, 0x8038, 0x8037, 0x8028, 0x8029, 0x8039, 0x8028, 0x8039, 0x8038,
    0x8029, 0x802A, 0x803A, 0x8029, 0x803A, 0x8039, 0x802A, 0x802B, 0x803B, 0x802A, 0x803B, 0x803A,
    0x802B, 0x802C, 0x803C, 0x802B, 0x803C, 0x803B, 0x802C, 0x802D, 0x803D, 0x802C, 0x803D, 0x803C,
    0x802D, 0x802E, 0x803E, 0x802D, 0x803E, 0x803D, 0x802E, 0x802F, 0x803F, 0x802E, 0x803F, 0x803E,
    0x802F, 0x8021, 0x8031, 0x802F, 0x8031, 0x803F, 0x803F, 0x8031, 0x803E, 0x803E, 0x8031, 0x803D,
    0x803D, 0x8031, 0x803C, 0x803C, 0x8031, 0x803B, 0x803B, 0x8031, 0x803A, 0x803A, 0x8031, 0x8039,
    0x8039, 0x8031, 0x8038, 0x8038, 0x8031, 0x8037, 0x8037, 0x8031, 0x8036, 0x8036, 0x8031, 0x8035,
    0x8035, 0x8031, 0x8034, 0x8034, 0x8031, 0x8033, 0x8033, 0x8031, 0x8032, 0x8032, 0x8031, 0x8030,
};
/* Tactical 12-Gauge: the barrel (the upper tube) to its inner end; the magazine
 * tube under it gets a cap in its own metal, not a bore. */
static const uint16_t k_ts2_t12_muzzle_p0s0_m5[] = {   /* piece 0 section 0, material 5 run */
    511, 513, 509, 513, 515, 509, 515, 517, 509, 517, 519, 509, 519, 521, 509,
    521, 523, 509, 523, 525, 509, 525, 503, 509, 503, 505, 509, 505, 507, 509,
};
static const XboxVrGunVertex k_ts2_t12_bore_p0s0_v[] = {   /* black: piece 0 section 0 */
    { 556, { 0.01978f, 0.06740f, 0.91089f }, { 0.7086f, 0.3913f } },
    { 554, { 0.02244f, 0.07909f, 0.91089f }, { 0.7086f, 0.5960f } },
    { 558, { 0.01168f, 0.05931f, 0.91089f }, { 0.7086f, 0.2415f } },
    { 560, { 0.00000f, 0.05666f, 0.91089f }, { 0.7086f, 0.1867f } },
    { 562, { -0.01168f, 0.05931f, 0.91089f }, { 0.7086f, 0.2415f } },
    { 564, { -0.01978f, 0.06740f, 0.91089f }, { 0.7086f, 0.3913f } },
    { 566, { -0.02244f, 0.07909f, 0.91089f }, { 0.7086f, 0.5960f } },
    { 568, { -0.01976f, 0.08986f, 0.91089f }, { 0.7086f, 0.8006f } },
    { 570, { -0.01170f, 0.09888f, 0.91089f }, { 0.7086f, 0.9504f } },
    { 548, { 0.00000f, 0.10154f, 0.91089f }, { 0.7086f, 1.0053f } },
    { 550, { 0.01170f, 0.09888f, 0.91089f }, { 0.7086f, 0.9504f } },
    { 552, { 0.01976f, 0.08986f, 0.91089f }, { 0.7086f, 0.8006f } },
    { 98, { 0.01278f, 0.08334f, 0.43555f }, { -0.1958f, 0.8857f } },
    { 135, { 0.02548f, 0.06999f, 0.43262f }, { -0.1945f, 0.7543f } },
    { 100, { 0.01278f, 0.08334f, 0.58398f }, { -0.6570f, 0.8857f } },
    { 137, { 0.02548f, 0.06999f, 0.58398f }, { -0.6570f, 0.7543f } },
    { 555, { 0.02244f, 0.07909f, 0.18945f }, { 1.0400f, 0.5960f } },
    { 553, { 0.01976f, 0.08986f, 0.18945f }, { 1.0400f, 0.8006f } },
    { 551, { 0.01166f, 0.09793f, 0.18945f }, { 1.0400f, 0.9504f } },
    { 549, { 0.00000f, 0.10154f, 0.18945f }, { 1.0400f, 1.0053f } },
    { 557, { 0.01978f, 0.06740f, 0.18945f }, { 1.0400f, 0.3913f } },
    { 559, { 0.01168f, 0.05931f, 0.18945f }, { 1.0400f, 0.2415f } },
    { 561, { 0.00000f, 0.05666f, 0.18945f }, { 1.0400f, 0.1867f } },
    { 563, { -0.01168f, 0.05931f, 0.18945f }, { 1.0400f, 0.2415f } },
    { 565, { -0.01978f, 0.06740f, 0.18945f }, { 1.0400f, 0.3913f } },
    { 567, { -0.02244f, 0.07909f, 0.18945f }, { 1.0400f, 0.5960f } },
    { 569, { -0.01976f, 0.08986f, 0.18945f }, { 1.0400f, 0.8006f } },
    { 571, { -0.01166f, 0.09793f, 0.18945f }, { 1.0400f, 0.9504f } },
};
static const uint16_t k_ts2_t12_bore_p0s0[] = {
    554, 0x8000, 556, 554, 0x8001, 0x8000, 556, 0x8002, 558, 556, 0x8000, 0x8002,
    558, 0x8003, 560, 558, 0x8002, 0x8003, 560, 0x8004, 562, 560, 0x8003, 0x8004,
    562, 0x8005, 564, 562, 0x8004, 0x8005, 564, 0x8006, 566, 564, 0x8005, 0x8006,
    566, 0x8007, 568, 566, 0x8006, 0x8007, 568, 0x8008, 570, 568, 0x8007, 0x8008,
    570, 0x8009, 548, 570, 0x8008, 0x8009, 548, 0x800A, 550, 548, 0x8009, 0x800A,
    550, 0x800B, 552, 550, 0x800A, 0x800B, 552, 0x8001, 554, 552, 0x800B, 0x8001,
    0x800C, 0x800D, 0x800E, 0x800D, 0x800F, 0x800E, 0x8000, 0x8001, 0x8010, 0x8001, 0x8011, 0x8010,
    0x8001, 0x800B, 0x8011, 0x800B, 0x8012, 0x8011, 0x800B, 0x800A, 0x8012, 0x800A, 0x8013, 0x8012,
    0x8010, 0x8014, 0x8000, 0x8014, 0x8002, 0x8000, 0x8014, 0x8015, 0x8002, 0x8015, 0x8003, 0x8002,
    0x8015, 0x8016, 0x8003, 0x8016, 0x8004, 0x8003, 0x8016, 0x8017, 0x8004, 0x8017, 0x8005, 0x8004,
    0x8017, 0x8018, 0x8005, 0x8018, 0x8006, 0x8005, 0x8018, 0x8019, 0x8006, 0x8019, 0x8007, 0x8006,
    0x8019, 0x801A, 0x8007, 0x801A, 0x8008, 0x8007, 0x801A, 0x801B, 0x8008, 0x801B, 0x8009, 0x8008,
    0x801B, 0x8013, 0x8009, 0x8013, 0x800A, 0x8009, 0x8014, 0x8010, 0x8015, 0x8015, 0x8010, 0x8016,
    0x8016, 0x8010, 0x8017, 0x8017, 0x8010, 0x8018, 0x8018, 0x8010, 0x8019, 0x8019, 0x8010, 0x801A,
    0x801A, 0x8010, 0x801B, 0x801B, 0x8010, 0x8013, 0x8013, 0x8010, 0x8012, 0x8012, 0x8010, 0x8011,
};
/* Soviet S47: the barrel to its inner end, and the grenade tube under it. */
static const XboxVrGunVertex k_ts2_s47_bore_p0s0_v[] = {   /* black: piece 0 section 0 */
    { 187, { -0.02059f, 0.06449f, 1.18170f }, { 0.4280f, 0.1153f } },
    { 185, { -0.02059f, 0.08912f, 1.18170f }, { 0.4280f, 0.5194f } },
    { 189, { -0.03936f, 0.05771f, 1.18170f }, { 0.4280f, 0.2225f } },
    { 191, { -0.05812f, 0.06449f, 1.18170f }, { 0.4280f, 0.5779f } },
    { 193, { -0.05812f, 0.08912f, 1.18170f }, { 0.4280f, 0.9820f } },
    { 195, { -0.03936f, 0.09590f, 1.18170f }, { 0.4280f, 0.8747f } },
    { 32, { -0.01799f, 0.06078f, 0.93437f }, { 0.4341f, 0.2501f } },
    { 34, { -0.01561f, 0.08928f, 0.93310f }, { 0.4431f, 0.5997f } },
    { 33, { -0.01799f, 0.06078f, 0.86709f }, { 0.8190f, 0.2501f } },
    { 35, { -0.01561f, 0.08928f, 0.86836f }, { 0.8100f, 0.5997f } },
    { 14, { -0.06310f, 0.08928f, 0.93310f }, { 0.4346f, 1.0697f } },
    { 16, { -0.05948f, 0.06082f, 0.93437f }, { 0.4341f, 0.7976f } },
    { 15, { -0.06310f, 0.08928f, 0.86836f }, { 0.5919f, 1.0697f } },
    { 17, { -0.05948f, 0.06082f, 0.86709f }, { 0.8190f, 0.7976f } },
    { 59, { -0.06072f, 0.06078f, 1.04609f }, { 0.8650f, 0.1088f } },
    { 61, { -0.06064f, 0.09041f, 1.02832f }, { 0.9662f, 0.5594f } },
    { 60, { -0.06072f, 0.06078f, 1.09687f }, { 0.1986f, 0.1088f } },
    { 62, { -0.06064f, 0.09041f, 1.09814f }, { 0.1585f, 0.5594f } },
    { 63, { -0.05120f, 0.09991f, 1.02959f }, { 0.9541f, 0.7217f } },
    { 64, { -0.05120f, 0.09991f, 1.09814f }, { 0.1677f, 0.7217f } },
    { 49, { -0.01799f, 0.06078f, 1.09687f }, { 0.1986f, 0.1088f } },
    { 51, { -0.01807f, 0.09041f, 1.09814f }, { 0.1901f, 0.5594f } },
    { 50, { -0.01799f, 0.06078f, 1.04609f }, { 0.8650f, 0.1088f } },
    { 52, { -0.01807f, 0.09041f, 1.02832f }, { 0.9662f, 0.5594f } },
    { 53, { -0.02751f, 0.09991f, 1.09814f }, { 0.1870f, 0.7217f } },
    { 54, { -0.02751f, 0.09991f, 1.02959f }, { 0.9541f, 0.7217f } },
    { 184, { -0.02059f, 0.08912f, 0.69443f }, { 0.9681f, 0.5194f } },
    { 186, { -0.02059f, 0.06449f, 0.69443f }, { 0.9681f, 0.1153f } },
    { 188, { -0.03936f, 0.05771f, 0.69443f }, { 0.9681f, 0.2225f } },
    { 190, { -0.05812f, 0.06449f, 0.69443f }, { 0.9681f, 0.5779f } },
    { 192, { -0.05812f, 0.08912f, 0.69443f }, { 0.9681f, 0.9820f } },
    { 194, { -0.03936f, 0.09590f, 0.69443f }, { 0.9681f, 0.8747f } },
    { 220, { -0.01247f, -0.00450f, 0.98847f }, { 0.1152f, 0.6545f } },
    { 218, { -0.03937f, 0.00364f, 0.98847f }, { 0.1152f, 0.9045f } },
    { 222, { 0.00384f, -0.02790f, 0.98847f }, { 0.1152f, 0.3455f } },
    { 224, { 0.00383f, -0.05592f, 0.98847f }, { 0.1152f, 0.0955f } },
    { 226, { -0.01249f, -0.07930f, 0.98847f }, { 0.1152f, 0.0000f } },
    { 228, { -0.03937f, -0.08743f, 0.98847f }, { 0.1152f, 0.0955f } },
    { 230, { -0.06623f, -0.07929f, 0.98847f }, { 0.1152f, 0.3455f } },
    { 232, { -0.08257f, -0.05709f, 0.98847f }, { 0.1152f, 0.6545f } },
    { 234, { -0.08381f, -0.02788f, 0.98847f }, { 0.1152f, 0.9045f } },
    { 216, { -0.06620f, -0.00575f, 0.98847f }, { 0.1152f, 1.0000f } },
    { 219, { -0.03937f, 0.00364f, 0.76934f }, { 0.4892f, 0.9045f } },
    { 217, { -0.06620f, -0.00575f, 0.76934f }, { 0.4892f, 1.0000f } },
    { 221, { -0.01247f, -0.00450f, 0.76934f }, { 0.4892f, 0.6545f } },
    { 223, { 0.00384f, -0.02790f, 0.76934f }, { 0.4892f, 0.3455f } },
    { 225, { 0.00383f, -0.05592f, 0.76934f }, { 0.4892f, 0.0955f } },
    { 227, { -0.01249f, -0.07930f, 0.76934f }, { 0.4892f, -0.0000f } },
    { 229, { -0.03937f, -0.08743f, 0.76934f }, { 0.4892f, 0.0955f } },
    { 231, { -0.06623f, -0.07929f, 0.76934f }, { 0.4892f, 0.3455f } },
    { 233, { -0.08257f, -0.05709f, 0.76934f }, { 0.4892f, 0.6545f } },
    { 235, { -0.08381f, -0.02788f, 0.76934f }, { 0.4892f, 0.9045f } },
};
static const uint16_t k_ts2_s47_bore_p0s0[] = {
    185, 0x8000, 187, 185, 0x8001, 0x8000, 187, 0x8002, 189, 187, 0x8000, 0x8002,
    189, 0x8003, 191, 189, 0x8002, 0x8003, 191, 0x8004, 193, 191, 0x8003, 0x8004,
    193, 0x8005, 195, 193, 0x8004, 0x8005, 195, 0x8001, 185, 195, 0x8005, 0x8001,
    0x8006, 0x8007, 0x8008, 0x8007, 0x8009, 0x8008, 0x800A, 0x800B, 0x800C, 0x800B, 0x800D, 0x800C,
    0x800E, 0x800F, 0x8010, 0x800F, 0x8011, 0x8010, 0x800F, 0x8012, 0x8011, 0x8012, 0x8013, 0x8011,
    0x8014, 0x8015, 0x8016, 0x8015, 0x8017, 0x8016, 0x8015, 0x8018, 0x8017, 0x8018, 0x8019, 0x8017,
    0x801A, 0x801B, 0x8001, 0x801B, 0x8000, 0x8001, 0x801B, 0x801C, 0x8000, 0x801C, 0x8002, 0x8000,
    0x801C, 0x801D, 0x8002, 0x801D, 0x8003, 0x8002, 0x801D, 0x801E, 0x8003, 0x801E, 0x8004, 0x8003,
    0x801E, 0x801F, 0x8004, 0x801F, 0x8005, 0x8004, 0x801F, 0x801A, 0x8005, 0x801A, 0x8001, 0x8005,
    0x801C, 0x801B, 0x801D, 0x801D, 0x801B, 0x801E, 0x801E, 0x801B, 0x801F, 0x801F, 0x801B, 0x801A,
    218, 0x8020, 220, 218, 0x8021, 0x8020, 220, 0x8022, 222, 220, 0x8020, 0x8022,
    222, 0x8023, 224, 222, 0x8022, 0x8023, 224, 0x8024, 226, 224, 0x8023, 0x8024,
    226, 0x8025, 228, 226, 0x8024, 0x8025, 228, 0x8026, 230, 228, 0x8025, 0x8026,
    230, 0x8027, 232, 230, 0x8026, 0x8027, 232, 0x8028, 234, 232, 0x8027, 0x8028,
    234, 0x8029, 216, 234, 0x8028, 0x8029, 216, 0x8021, 218, 216, 0x8029, 0x8021,
    0x8020, 0x8021, 0x802A, 0x8021, 0x802B, 0x802A, 0x802A, 0x802C, 0x8020, 0x802C, 0x8022, 0x8020,
    0x802C, 0x802D, 0x8022, 0x802D, 0x8023, 0x8022, 0x802D, 0x802E, 0x8023, 0x802E, 0x8024, 0x8023,
    0x802E, 0x802F, 0x8024, 0x802F, 0x8025, 0x8024, 0x802F, 0x8030, 0x8025, 0x8030, 0x8026, 0x8025,
    0x8030, 0x8031, 0x8026, 0x8031, 0x8027, 0x8026, 0x8031, 0x8032, 0x8027, 0x8032, 0x8028, 0x8027,
    0x8032, 0x8033, 0x8028, 0x8033, 0x8029, 0x8028, 0x8033, 0x802B, 0x8029, 0x802B, 0x8021, 0x8029,
    0x802C, 0x802A, 0x802D, 0x802D, 0x802A, 0x802E, 0x802E, 0x802A, 0x802B, 0x802E, 0x802B, 0x802F,
    0x802F, 0x802B, 0x8030, 0x8030, 0x802B, 0x8031, 0x8031, 0x802B, 0x8032, 0x8032, 0x802B, 0x8033,
};
/* Vintage Rifle: a disc in the barrel's mouth (no inner end in the model); the
 * magazine tube under it gets a cap in its own metal. */
static const uint16_t k_ts2_vintage_muzzle_p0s0_m1[] = {   /* piece 0 section 0, material 1 run */
    457, 455, 459, 455, 453, 459, 453, 451, 459, 451, 449, 459, 449, 447, 459,
    447, 445, 459, 445, 443, 459, 443, 441, 459, 441, 463, 459, 463, 461, 459,
};
static const XboxVrGunVertex k_ts2_vintage_bore_p0s0_v[] = {   /* black: piece 0 section 0 */
    { 518, { 0.00000f, 0.02805f, 1.15604f }, { 2.9931f, 1.2471f } },
    { 516, { 0.00987f, 0.03074f, 1.15604f }, { 2.9931f, 1.0804f } },
    { 520, { -0.00987f, 0.03074f, 1.15604f }, { 2.9931f, 1.4138f } },
    { 498, { -0.01710f, 0.03699f, 1.15604f }, { 2.9931f, -0.4196f } },
    { 500, { -0.01882f, 0.04690f, 1.15604f }, { 2.9931f, -0.2529f } },
    { 502, { -0.01709f, 0.05679f, 1.15604f }, { 2.9931f, -0.0862f } },
    { 504, { -0.00989f, 0.06398f, 1.15604f }, { 2.9931f, 0.0804f } },
    { 506, { 0.00000f, 0.06667f, 1.15604f }, { 2.9931f, 0.2471f } },
    { 508, { 0.00989f, 0.06398f, 1.15604f }, { 2.9931f, 0.4138f } },
    { 510, { 0.01709f, 0.05679f, 1.15604f }, { 2.9931f, 0.5804f } },
    { 512, { 0.01882f, 0.04690f, 1.15604f }, { 2.9931f, 0.7471f } },
    { 514, { 0.01710f, 0.03699f, 1.15604f }, { 2.9931f, 0.9138f } },
    { 518, { 0.00000f, 0.02805f, 1.13518f }, { 2.9931f, 1.2471f } },
    { 516, { 0.00987f, 0.03074f, 1.13518f }, { 2.9931f, 1.0804f } },
    { 520, { -0.00987f, 0.03074f, 1.13518f }, { 2.9931f, 1.4138f } },
    { 498, { -0.01710f, 0.03699f, 1.13518f }, { 2.9931f, -0.4196f } },
    { 500, { -0.01882f, 0.04690f, 1.13518f }, { 2.9931f, -0.2529f } },
    { 502, { -0.01709f, 0.05679f, 1.13518f }, { 2.9931f, -0.0862f } },
    { 504, { -0.00989f, 0.06398f, 1.13518f }, { 2.9931f, 0.0804f } },
    { 506, { 0.00000f, 0.06667f, 1.13518f }, { 2.9931f, 0.2471f } },
    { 508, { 0.00989f, 0.06398f, 1.13518f }, { 2.9931f, 0.4138f } },
    { 510, { 0.01709f, 0.05679f, 1.13518f }, { 2.9931f, 0.5804f } },
    { 512, { 0.01882f, 0.04690f, 1.13518f }, { 2.9931f, 0.7471f } },
    { 514, { 0.01710f, 0.03699f, 1.13518f }, { 2.9931f, 0.9138f } },
};
static const uint16_t k_ts2_vintage_bore_p0s0[] = {
    516, 0x8000, 518, 516, 0x8001, 0x8000, 518, 0x8002, 520, 518, 0x8000, 0x8002,
    520, 0x8003, 498, 520, 0x8002, 0x8003, 498, 0x8004, 500, 498, 0x8003, 0x8004,
    500, 0x8005, 502, 500, 0x8004, 0x8005, 502, 0x8006, 504, 502, 0x8005, 0x8006,
    504, 0x8007, 506, 504, 0x8006, 0x8007, 506, 0x8008, 508, 506, 0x8007, 0x8008,
    508, 0x8009, 510, 508, 0x8008, 0x8009, 510, 0x800A, 512, 510, 0x8009, 0x800A,
    512, 0x800B, 514, 512, 0x800A, 0x800B, 514, 0x8001, 516, 514, 0x800B, 0x8001,
    0x8001, 0x800C, 0x8000, 0x8001, 0x800D, 0x800C, 0x8000, 0x800E, 0x8002, 0x8000, 0x800C, 0x800E,
    0x8002, 0x800F, 0x8003, 0x8002, 0x800E, 0x800F, 0x8003, 0x8010, 0x8004, 0x8003, 0x800F, 0x8010,
    0x8004, 0x8011, 0x8005, 0x8004, 0x8010, 0x8011, 0x8005, 0x8012, 0x8006, 0x8005, 0x8011, 0x8012,
    0x8006, 0x8013, 0x8007, 0x8006, 0x8012, 0x8013, 0x8007, 0x8014, 0x8008, 0x8007, 0x8013, 0x8014,
    0x8008, 0x8015, 0x8009, 0x8008, 0x8014, 0x8015, 0x8009, 0x8016, 0x800A, 0x8009, 0x8015, 0x8016,
    0x800A, 0x8017, 0x800B, 0x800A, 0x8016, 0x8017, 0x800B, 0x800D, 0x8001, 0x800B, 0x8017, 0x800D,
    0x8017, 0x8016, 0x800D, 0x8016, 0x8015, 0x800D, 0x8015, 0x8014, 0x800D, 0x8014, 0x8013, 0x800D,
    0x8013, 0x8012, 0x800D, 0x8012, 0x8011, 0x800D, 0x8011, 0x8010, 0x800D, 0x8010, 0x800F, 0x800D,
    0x800F, 0x800E, 0x800D, 0x800E, 0x800C, 0x800D,
};
/* Plasma Autorifle: its two front openings. */
static const XboxVrGunVertex k_ts2_plasma_bore_p0s0_v[] = {   /* black: piece 0 section 0 */
    { 650, { 0.02409f, 0.01610f, 0.53869f }, { -0.4059f, 0.0406f } },
    { 649, { 0.03529f, 0.03203f, 0.53869f }, { -0.4059f, 0.2669f } },
    { 644, { 0.00120f, 0.01061f, 0.53869f }, { -0.4058f, 0.0000f } },
    { 643, { -0.02407f, 0.01608f, 0.53869f }, { -0.4057f, 0.1493f } },
    { 645, { -0.03529f, 0.03203f, 0.53869f }, { -0.4056f, 0.4229f } },
    { 664, { -0.01471f, 0.07273f, 0.53869f }, { -0.4056f, 1.0042f } },
    { 653, { 0.01474f, 0.07272f, 0.53869f }, { -0.4057f, 0.9414f } },
    { 650, { 0.02409f, 0.01610f, 0.50212f }, { -0.4059f, 0.0406f } },
    { 649, { 0.03529f, 0.03203f, 0.50212f }, { -0.4059f, 0.2669f } },
    { 644, { 0.00120f, 0.01061f, 0.50212f }, { -0.4058f, 0.0000f } },
    { 643, { -0.02407f, 0.01608f, 0.50212f }, { -0.4057f, 0.1493f } },
    { 645, { -0.03529f, 0.03203f, 0.50212f }, { -0.4056f, 0.4229f } },
    { 664, { -0.01471f, 0.07273f, 0.50212f }, { -0.4056f, 1.0042f } },
    { 653, { 0.01474f, 0.07272f, 0.50212f }, { -0.4057f, 0.9414f } },
    { 276, { 0.04417f, -0.09160f, 0.42495f }, { 1.8993f, -0.0730f } },
    { 275, { 0.04417f, -0.05496f, 0.42495f }, { 1.8993f, 0.8252f } },
    { 278, { 0.02164f, -0.10321f, 0.42495f }, { 1.8993f, -0.3725f } },
    { 280, { -0.02164f, -0.10321f, 0.42495f }, { 1.8993f, -0.3725f } },
    { 389, { -0.04417f, -0.09160f, 0.42495f }, { 1.8993f, -0.0730f } },
    { 271, { -0.04417f, -0.05496f, 0.42495f }, { 1.8993f, 0.8252f } },
    { 269, { -0.01065f, -0.04382f, 0.42495f }, { 1.8993f, 1.1246f } },
    { 267, { 0.01065f, -0.04382f, 0.42495f }, { 1.8993f, 1.1246f } },
    { 272, { 0.04417f, -0.09160f, 0.30117f }, { 0.8258f, -0.0730f } },
    { 273, { 0.04417f, -0.05496f, 0.30117f }, { 0.8258f, 0.8252f } },
    { 281, { -0.02164f, -0.10321f, 0.30117f }, { 0.8258f, -0.3725f } },
    { 279, { 0.02164f, -0.10321f, 0.30117f }, { 0.8258f, -0.3725f } },
    { 283, { -0.04417f, -0.09160f, 0.30117f }, { 0.8258f, -0.0730f } },
    { 386, { -0.04417f, -0.05496f, 0.30117f }, { 0.8258f, 0.8252f } },
    { 266, { 0.01065f, -0.04382f, 0.30117f }, { 0.8258f, 1.1246f } },
    { 268, { -0.01065f, -0.04382f, 0.30117f }, { 0.8258f, 1.1246f } },
};
static const uint16_t k_ts2_plasma_bore_p0s0[] = {
    649, 0x8000, 650, 649, 0x8001, 0x8000, 650, 0x8002, 644, 650, 0x8000, 0x8002,
    644, 0x8003, 643, 644, 0x8002, 0x8003, 643, 0x8004, 645, 643, 0x8003, 0x8004,
    645, 0x8005, 664, 645, 0x8004, 0x8005, 664, 0x8006, 653, 664, 0x8005, 0x8006,
    653, 0x8001, 649, 653, 0x8006, 0x8001, 0x8001, 0x8007, 0x8000, 0x8001, 0x8008, 0x8007,
    0x8000, 0x8009, 0x8002, 0x8000, 0x8007, 0x8009, 0x8002, 0x800A, 0x8003, 0x8002, 0x8009, 0x800A,
    0x8003, 0x800B, 0x8004, 0x8003, 0x800A, 0x800B, 0x8004, 0x800C, 0x8005, 0x8004, 0x800B, 0x800C,
    0x8005, 0x800D, 0x8006, 0x8005, 0x800C, 0x800D, 0x8006, 0x8008, 0x8001, 0x8006, 0x800D, 0x8008,
    0x800D, 0x800C, 0x8008, 0x800C, 0x800B, 0x8008, 0x800B, 0x800A, 0x8008, 0x800A, 0x8009, 0x8008,
    0x8009, 0x8007, 0x8008, 275, 0x800E, 276, 275, 0x800F, 0x800E, 276, 0x8010, 278,
    276, 0x800E, 0x8010, 278, 0x8011, 280, 278, 0x8010, 0x8011, 280, 0x8012, 389,
    280, 0x8011, 0x8012, 389, 0x8013, 271, 389, 0x8012, 0x8013, 271, 0x8014, 269,
    271, 0x8013, 0x8014, 269, 0x8015, 267, 269, 0x8014, 0x8015, 267, 0x800F, 275,
    267, 0x8015, 0x800F, 0x8016, 0x800E, 0x8017, 0x800E, 0x800F, 0x8017, 0x8018, 0x8011, 0x8019,
    0x8011, 0x8010, 0x8019, 0x800E, 0x8016, 0x8010, 0x8016, 0x8019, 0x8010, 0x8019, 0x8011, 0x8010,
    0x8019, 0x8018, 0x8011, 0x8018, 0x8012, 0x8011, 0x8018, 0x801A, 0x8012, 0x801B, 0x8013, 0x801A,
    0x8013, 0x8012, 0x801A, 0x801B, 0x8013, 0x801A, 0x8013, 0x8012, 0x801A, 0x8017, 0x800F, 0x801C,
    0x800F, 0x8015, 0x801C, 0x8015, 0x801D, 0x801C, 0x8015, 0x8014, 0x801D, 0x8014, 0x801B, 0x801D,
    0x8014, 0x8013, 0x801B, 0x8019, 0x8016, 0x8018, 0x8018, 0x8016, 0x801A, 0x801A, 0x8016, 0x801B,
    0x801B, 0x8016, 0x801D, 0x801D, 0x8016, 0x801C, 0x801C, 0x8016, 0x8017,
};
/* Flamethrower: a disc in the nozzle's mouth (no inner end in the model). */
static const XboxVrGunVertex k_ts2_flamer_bore_p0s0_v[] = {   /* black: piece 0 section 0 */
    { 640, { -0.02562f, -0.04515f, 0.72933f }, { 1.0030f, 0.7661f } },
    { 642, { -0.01576f, -0.05076f, 0.72467f }, { 1.0030f, 0.8830f } },
    { 638, { -0.03353f, -0.03783f, 0.73671f }, { 1.0030f, 0.6492f } },
    { 636, { -0.03865f, -0.02791f, 0.74574f }, { 1.0030f, 0.5323f } },
    { 634, { -0.04030f, -0.01633f, 0.75549f }, { 1.0030f, 0.4155f } },
    { 632, { -0.03866f, -0.00568f, 0.76528f }, { 1.0030f, 0.2988f } },
    { 630, { -0.03352f, 0.00427f, 0.77337f }, { 1.0030f, 0.1821f } },
    { 628, { -0.02563f, 0.01255f, 0.78073f }, { 1.0030f, 0.0654f } },
    { 626, { -0.01575f, 0.01719f, 0.78539f }, { 1.0030f, -0.0511f } },
    { 624, { -0.00488f, 0.01907f, 0.78728f }, { 1.0030f, -0.1676f } },
    { 622, { 0.00599f, 0.01719f, 0.78539f }, { 1.0030f, -0.2841f } },
    { 620, { 0.01586f, 0.01255f, 0.78073f }, { 1.0030f, -0.4006f } },
    { 618, { 0.02375f, 0.00427f, 0.77337f }, { 1.0030f, -0.5172f } },
    { 616, { 0.02890f, -0.00568f, 0.76528f }, { 1.0030f, -0.6338f } },
    { 614, { 0.03054f, -0.01633f, 0.75549f }, { 1.0030f, -0.7505f } },
    { 612, { 0.02889f, -0.02791f, 0.74574f }, { 1.0030f, -0.8673f } },
    { 610, { 0.02377f, -0.03783f, 0.73671f }, { 1.0030f, -0.9843f } },
    { 608, { 0.01585f, -0.04515f, 0.72933f }, { 1.0030f, -1.1012f } },
    { 606, { 0.00599f, -0.05076f, 0.72467f }, { 1.0030f, -1.2182f } },
    { 644, { -0.00488f, -0.05264f, 0.72278f }, { 1.0030f, 1.0000f } },
    { 640, { -0.02562f, -0.01519f, 0.69567f }, { 1.0030f, 0.7661f } },
    { 642, { -0.01576f, -0.02080f, 0.69101f }, { 1.0030f, 0.8830f } },
    { 638, { -0.03353f, -0.00787f, 0.70305f }, { 1.0030f, 0.6492f } },
    { 636, { -0.03865f, 0.00205f, 0.71208f }, { 1.0030f, 0.5323f } },
    { 634, { -0.04030f, 0.01363f, 0.72183f }, { 1.0030f, 0.4155f } },
    { 632, { -0.03866f, 0.02429f, 0.73163f }, { 1.0030f, 0.2988f } },
    { 630, { -0.03352f, 0.03423f, 0.73971f }, { 1.0030f, 0.1821f } },
    { 628, { -0.02563f, 0.04252f, 0.74707f }, { 1.0030f, 0.0654f } },
    { 626, { -0.01575f, 0.04715f, 0.75173f }, { 1.0030f, -0.0511f } },
    { 624, { -0.00488f, 0.04903f, 0.75362f }, { 1.0030f, -0.1676f } },
    { 622, { 0.00599f, 0.04715f, 0.75173f }, { 1.0030f, -0.2841f } },
    { 620, { 0.01586f, 0.04252f, 0.74707f }, { 1.0030f, -0.4006f } },
    { 618, { 0.02375f, 0.03423f, 0.73971f }, { 1.0030f, -0.5172f } },
    { 616, { 0.02890f, 0.02429f, 0.73163f }, { 1.0030f, -0.6338f } },
    { 614, { 0.03054f, 0.01363f, 0.72183f }, { 1.0030f, -0.7505f } },
    { 612, { 0.02889f, 0.00205f, 0.71208f }, { 1.0030f, -0.8673f } },
    { 610, { 0.02377f, -0.00787f, 0.70305f }, { 1.0030f, -0.9843f } },
    { 608, { 0.01585f, -0.01519f, 0.69567f }, { 1.0030f, -1.1012f } },
    { 606, { 0.00599f, -0.02080f, 0.69101f }, { 1.0030f, -1.2182f } },
    { 644, { -0.00488f, -0.02268f, 0.68913f }, { 1.0030f, 1.0000f } },
};
static const uint16_t k_ts2_flamer_bore_p0s0[] = {
    642, 0x8000, 640, 642, 0x8001, 0x8000, 640, 0x8002, 638, 640, 0x8000, 0x8002,
    638, 0x8003, 636, 638, 0x8002, 0x8003, 636, 0x8004, 634, 636, 0x8003, 0x8004,
    634, 0x8005, 632, 634, 0x8004, 0x8005, 632, 0x8006, 630, 632, 0x8005, 0x8006,
    630, 0x8007, 628, 630, 0x8006, 0x8007, 628, 0x8008, 626, 628, 0x8007, 0x8008,
    626, 0x8009, 624, 626, 0x8008, 0x8009, 624, 0x800A, 622, 624, 0x8009, 0x800A,
    622, 0x800B, 620, 622, 0x800A, 0x800B, 620, 0x800C, 618, 620, 0x800B, 0x800C,
    618, 0x800D, 616, 618, 0x800C, 0x800D, 616, 0x800E, 614, 616, 0x800D, 0x800E,
    614, 0x800F, 612, 614, 0x800E, 0x800F, 612, 0x8010, 610, 612, 0x800F, 0x8010,
    610, 0x8011, 608, 610, 0x8010, 0x8011, 608, 0x8012, 606, 608, 0x8011, 0x8012,
    606, 0x8013, 644, 606, 0x8012, 0x8013, 644, 0x8001, 642, 644, 0x8013, 0x8001,
    0x8001, 0x8014, 0x8000, 0x8001, 0x8015, 0x8014, 0x8000, 0x8016, 0x8002, 0x8000, 0x8014, 0x8016,
    0x8002, 0x8017, 0x8003, 0x8002, 0x8016, 0x8017, 0x8003, 0x8018, 0x8004, 0x8003, 0x8017, 0x8018,
    0x8004, 0x8019, 0x8005, 0x8004, 0x8018, 0x8019, 0x8005, 0x801A, 0x8006, 0x8005, 0x8019, 0x801A,
    0x8006, 0x801B, 0x8007, 0x8006, 0x801A, 0x801B, 0x8007, 0x801C, 0x8008, 0x8007, 0x801B, 0x801C,
    0x8008, 0x801D, 0x8009, 0x8008, 0x801C, 0x801D, 0x8009, 0x801E, 0x800A, 0x8009, 0x801D, 0x801E,
    0x800A, 0x801F, 0x800B, 0x800A, 0x801E, 0x801F, 0x800B, 0x8020, 0x800C, 0x800B, 0x801F, 0x8020,
    0x800C, 0x8021, 0x800D, 0x800C, 0x8020, 0x8021, 0x800D, 0x8022, 0x800E, 0x800D, 0x8021, 0x8022,
    0x800E, 0x8023, 0x800F, 0x800E, 0x8022, 0x8023, 0x800F, 0x8024, 0x8010, 0x800F, 0x8023, 0x8024,
    0x8010, 0x8025, 0x8011, 0x8010, 0x8024, 0x8025, 0x8011, 0x8026, 0x8012, 0x8011, 0x8025, 0x8026,
    0x8012, 0x8027, 0x8013, 0x8012, 0x8026, 0x8027, 0x8013, 0x8015, 0x8001, 0x8013, 0x8027, 0x8015,
    0x8027, 0x8026, 0x8015, 0x8026, 0x8025, 0x8015, 0x8025, 0x8014, 0x8015, 0x8025, 0x8024, 0x8014,
    0x8024, 0x8016, 0x8014, 0x8024, 0x8023, 0x8016, 0x8023, 0x8017, 0x8016, 0x8023, 0x8022, 0x8017,
    0x8022, 0x8018, 0x8017, 0x8022, 0x8021, 0x8018, 0x8021, 0x8019, 0x8018, 0x8021, 0x8020, 0x8019,
    0x8020, 0x801A, 0x8019, 0x8020, 0x801F, 0x801A, 0x801F, 0x801B, 0x801A, 0x801F, 0x801E, 0x801B,
    0x801E, 0x801C, 0x801B, 0x801E, 0x801D, 0x801C,
};
/* Fire Extinguisher: the inside of the horn, to its throat. */
static const XboxVrGunVertex k_ts2_fireext_bore_p0s0_v[] = {   /* black: piece 0 section 0 */
    { 1089, { 0.14458f, 0.07910f, 0.19593f }, { 0.0482f, 1.0180f } },
    { 1085, { 0.14365f, 0.08636f, 0.19593f }, { 0.1019f, 1.0180f } },
    { 1093, { 0.14365f, 0.07183f, 0.19593f }, { -0.0055f, 1.0180f } },
    { 1092, { 0.13896f, 0.06464f, 0.19593f }, { -0.0627f, 1.0180f } },
    { 1096, { 0.13341f, 0.05931f, 0.19593f }, { -0.1269f, 1.0180f } },
    { 1103, { 0.12517f, 0.05500f, 0.19593f }, { 0.8499f, 1.0131f } },
    { 1104, { 0.11618f, 0.05251f, 0.19593f }, { 0.9164f, 1.0131f } },
    { 1106, { 0.10643f, 0.05171f, 0.19593f }, { 0.9125f, 1.0131f } },
    { 1108, { 0.09669f, 0.05252f, 0.19593f }, { 0.9086f, 1.0131f } },
    { 1114, { 0.08771f, 0.05501f, 0.19593f }, { 1.1660f, 1.0180f } },
    { 1116, { 0.07947f, 0.05932f, 0.19593f }, { 1.0911f, 1.0180f } },
    { 1118, { 0.07296f, 0.06462f, 0.19593f }, { 1.0268f, 1.0180f } },
    { 1127, { 0.06924f, 0.07184f, 0.19593f }, { 0.9697f, 1.0180f } },
    { 1055, { 0.06734f, 0.07910f, 0.19593f }, { 0.9160f, 1.0180f } },
    { 1056, { 0.06924f, 0.08635f, 0.19593f }, { 0.8623f, 1.0180f } },
    { 1058, { 0.07298f, 0.09266f, 0.19593f }, { 0.8052f, 1.0180f } },
    { 1060, { 0.07947f, 0.09887f, 0.19593f }, { 0.7410f, 1.0180f } },
    { 1062, { 0.08770f, 0.10318f, 0.19593f }, { 0.6661f, 1.0180f } },
    { 1066, { 0.09668f, 0.10569f, 0.19593f }, { 0.5787f, 1.0180f } },
    { 1068, { 0.10643f, 0.10649f, 0.19593f }, { 0.4821f, 1.0180f } },
    { 1070, { 0.11619f, 0.10569f, 0.19593f }, { 0.3855f, 1.0180f } },
    { 1072, { 0.12518f, 0.10319f, 0.19593f }, { 0.2981f, 1.0180f } },
    { 1076, { 0.13342f, 0.09888f, 0.19593f }, { 0.2232f, 1.0180f } },
    { 1078, { 0.13894f, 0.09264f, 0.19593f }, { 0.1590f, 1.0180f } },
    { 1082, { 0.11821f, 0.07909f, 0.02637f }, { 0.0482f, 0.0059f } },
    { 1083, { 0.11827f, 0.08145f, 0.02637f }, { 0.1166f, 0.0059f } },
    { 1086, { 0.11830f, 0.07592f, 0.02637f }, { -0.0203f, 0.0059f } },
    { 1090, { 0.11667f, 0.07278f, 0.02637f }, { -0.0937f, 0.0059f } },
    { 1097, { 0.11425f, 0.07047f, 0.02637f }, { -0.1761f, 0.0059f } },
    { 1099, { 0.11026f, 0.06909f, 0.02637f }, { -0.2692f, 0.0059f } },
    { 1110, { 0.09488f, 0.06837f, 0.02637f }, { 0.9031f, 0.0306f } },
    { 1111, { 0.09835f, 0.06778f, 0.02637f }, { 0.9060f, 0.0306f } },
    { 1105, { 0.10719f, 0.06831f, 0.02637f }, { 0.9132f, 0.0306f } },
    { 1107, { 0.10326f, 0.06724f, 0.02637f }, { 0.9094f, 0.0306f } },
    { 1124, { 0.08589f, 0.07909f, 0.02637f }, { 0.9160f, 0.0059f } },
    { 1125, { 0.08585f, 0.07566f, 0.02637f }, { 0.9601f, 0.0059f } },
    { 1121, { 0.08767f, 0.07227f, 0.02637f }, { 1.0066f, 0.0059f } },
    { 1117, { 0.09133f, 0.06986f, 0.02637f }, { 1.0578f, 0.0059f } },
    { 1052, { 0.08587f, 0.08166f, 0.02637f }, { 0.8719f, 0.0059f } },
    { 1075, { 0.11020f, 0.08816f, 0.02637f }, { 0.3656f, 0.0059f } },
    { 1077, { 0.11417f, 0.08683f, 0.02637f }, { 0.2725f, 0.0059f } },
    { 1079, { 0.11660f, 0.08457f, 0.02637f }, { 0.1900f, 0.0059f } },
    { 1065, { 0.09495f, 0.08893f, 0.02637f }, { 0.7150f, 0.0059f } },
    { 1067, { 0.09834f, 0.09041f, 0.02637f }, { 0.6445f, 0.0059f } },
    { 1069, { 0.10330f, 0.08999f, 0.02637f }, { 0.5605f, 0.0059f } },
    { 1071, { 0.10719f, 0.08990f, 0.02637f }, { 0.4648f, 0.0059f } },
    { 1059, { 0.08771f, 0.08505f, 0.02637f }, { 0.8255f, 0.0059f } },
    { 1061, { 0.09138f, 0.08745f, 0.02637f }, { 0.7742f, 0.0059f } },
    { 408, { 0.09563f, 0.08063f, 0.02637f }, { 1.0000f, -0.0000f } },
    { 401, { 0.09893f, 0.07309f, 0.02637f }, { 0.9361f, 0.0781f } },
    { 381, { 0.10123f, 0.08648f, 0.02637f }, { 0.7501f, -0.0017f } },
    { 400, { 0.10641f, 0.07222f, 0.02637f }, { 0.9088f, 0.0781f } },
    { 390, { 0.11050f, 0.07790f, 0.02637f }, { 0.8951f, 0.0767f } },
    { 386, { 0.10833f, 0.08422f, 0.02637f }, { 0.2501f, -0.0017f } },
};
static const uint16_t k_ts2_fireext_bore_p0s0[] = {
    1085, 0x8000, 1089, 1085, 0x8001, 0x8000, 1089, 0x8002, 1093, 1089, 0x8000, 0x8002,
    1093, 0x8003, 1092, 1093, 0x8002, 0x8003, 1092, 0x8004, 1096, 1092, 0x8003, 0x8004,
    1096, 0x8005, 1103, 1096, 0x8004, 0x8005, 1103, 0x8006, 1104, 1103, 0x8005, 0x8006,
    1104, 0x8007, 1106, 1104, 0x8006, 0x8007, 1106, 0x8008, 1108, 1106, 0x8007, 0x8008,
    1108, 0x8009, 1114, 1108, 0x8008, 0x8009, 1114, 0x800A, 1116, 1114, 0x8009, 0x800A,
    1116, 0x800B, 1118, 1116, 0x800A, 0x800B, 1118, 0x800C, 1127, 1118, 0x800B, 0x800C,
    1127, 0x800D, 1055, 1127, 0x800C, 0x800D, 1055, 0x800E, 1056, 1055, 0x800D, 0x800E,
    1056, 0x800F, 1058, 1056, 0x800E, 0x800F, 1058, 0x8010, 1060, 1058, 0x800F, 0x8010,
    1060, 0x8011, 1062, 1060, 0x8010, 0x8011, 1062, 0x8012, 1066, 1062, 0x8011, 0x8012,
    1066, 0x8013, 1068, 1066, 0x8012, 0x8013, 1068, 0x8014, 1070, 1068, 0x8013, 0x8014,
    1070, 0x8015, 1072, 1070, 0x8014, 0x8015, 1072, 0x8016, 1076, 1072, 0x8015, 0x8016,
    1076, 0x8017, 1078, 1076, 0x8016, 0x8017, 1078, 0x8001, 1085, 1078, 0x8017, 0x8001,
    0x8018, 0x8000, 0x8019, 0x8000, 0x8001, 0x8019, 0x801A, 0x8002, 0x8018, 0x8002, 0x8000, 0x8018,
    0x801B, 0x8003, 0x801A, 0x8003, 0x8002, 0x801A, 0x8003, 0x801B, 0x8004, 0x801B, 0x801C, 0x8004,
    0x801C, 0x8005, 0x8004, 0x801C, 0x801D, 0x8005, 0x801E, 0x8009, 0x801F, 0x8009, 0x8008, 0x801F,
    0x8006, 0x8020, 0x8007, 0x8020, 0x8021, 0x8007, 0x8021, 0x8008, 0x8007, 0x8021, 0x801F, 0x8008,
    0x8022, 0x800D, 0x8023, 0x800D, 0x800C, 0x8023, 0x8020, 0x8006, 0x801D, 0x8006, 0x8005, 0x801D,
    0x8023, 0x800C, 0x8024, 0x800C, 0x800B, 0x8024, 0x8009, 0x801E, 0x800A, 0x801E, 0x8025, 0x800A,
    0x8025, 0x800B, 0x800A, 0x8025, 0x8024, 0x800B, 0x8026, 0x800E, 0x8022, 0x800E, 0x800D, 0x8022,
    0x8015, 0x8027, 0x8016, 0x8027, 0x8028, 0x8016, 0x8028, 0x8017, 0x8016, 0x8028, 0x8029, 0x8017,
    0x8029, 0x8001, 0x8017, 0x8029, 0x8019, 0x8001, 0x8011, 0x802A, 0x8012, 0x802A, 0x802B, 0x8012,
    0x802B, 0x8013, 0x8012, 0x802B, 0x802C, 0x8013, 0x802C, 0x8014, 0x8013, 0x802C, 0x802D, 0x8014,
    0x802D, 0x8015, 0x8014, 0x802D, 0x8027, 0x8015, 0x800E, 0x8026, 0x800F, 0x8026, 0x802E, 0x800F,
    0x802E, 0x8010, 0x800F, 0x802E, 0x802F, 0x8010, 0x802F, 0x8011, 0x8010, 0x802F, 0x802A, 0x8011,
    0x8030, 0x8031, 0x8032, 0x8031, 0x8033, 0x8032, 0x8033, 0x8034, 0x8032, 0x8034, 0x8035, 0x8032,
};

/* VR: more openings closed on five guns, each covered over its own rim's
 * vertices with the least-area triangles, wound as its neighbours, in the
 * texture of the run that borders it (found from all round with every entry
 * above applied, and picked by hand). The Grenade Launcher and the Rocket
 * Launcher stay as they are. */
/* Garrett Revolver: the open back end of the web under the barrel, and the
 * cylinder's missing front face: its back face (the chambers) again, on vertices
 * of its own at the front rim. */
static const uint16_t k_ts2_magnum_gap_p0s0_m1[] = {   /* piece 0 section 0, material 1 run */
    401, 926, 442, 926, 444, 442, 401, 403, 926, 403, 405, 931, 405, 407, 933,
    407, 508, 933,
};
static const uint16_t k_ts2_magnum_gap_p0s0_m2[] = {   /* piece 0 section 0, material 2 run */
    403, 931, 926, 405, 933, 931,
};
static const XboxVrGunVertex k_ts2_magnum_gap_p2s0_m1_v[] = {   /* the cylinder's back face (material 3 run, its chambers) again at its front */
    { 73, { 0.04219f, 0.08281f, 0.21687f }, { 0.9045f, 0.5878f } },
    { 75, { 0.05000f, 0.06719f, 0.21687f }, { 0.9755f, 0.3090f } },
    { 46, { 0.00000f, 0.05156f, 0.21687f }, { 0.5000f, 0.0000f } },
    { 44, { 0.05313f, 0.05156f, 0.21687f }, { 1.0000f, 0.0000f } },
    { 72, { 0.03125f, 0.09375f, 0.21687f }, { 0.7939f, 0.8090f } },
    { 70, { 0.01562f, 0.10156f, 0.21687f }, { 0.6545f, 0.9511f } },
    { 68, { 0.00000f, 0.10312f, 0.21687f }, { 0.5000f, 1.0000f } },
    { 67, { -0.01562f, 0.10156f, 0.21687f }, { 0.3455f, 0.9511f } },
    { 65, { -0.03125f, 0.09375f, 0.21687f }, { 0.2061f, 0.8090f } },
    { 63, { -0.04219f, 0.08281f, 0.21687f }, { 0.0955f, 0.5878f } },
    { 62, { -0.05000f, 0.06719f, 0.21687f }, { 0.0245f, 0.3090f } },
    { 60, { -0.05313f, 0.05156f, 0.21687f }, { -0.0000f, 0.0000f } },
    { 58, { -0.05000f, 0.03438f, 0.21687f }, { 0.0245f, 0.3090f } },
    { 57, { -0.04219f, 0.02031f, 0.21687f }, { 0.0955f, 0.5878f } },
    { 55, { -0.03125f, 0.00781f, 0.21687f }, { 0.2061f, 0.8090f } },
    { 53, { -0.01562f, 0.00156f, 0.21687f }, { 0.3455f, 0.9511f } },
    { 52, { 0.00000f, -0.00156f, 0.21687f }, { 0.5000f, 1.0000f } },
    { 50, { 0.01562f, 0.00156f, 0.21687f }, { 0.6545f, 0.9511f } },
    { 48, { 0.03125f, 0.00781f, 0.21687f }, { 0.7939f, 0.8090f } },
    { 47, { 0.04219f, 0.02031f, 0.21687f }, { 0.9045f, 0.5878f } },
    { 45, { 0.05000f, 0.03438f, 0.21687f }, { 0.9755f, 0.3090f } },
};
static const uint16_t k_ts2_magnum_gap_p2s0_m1[] = {
    0x8000, 0x8002, 0x8001, 0x8002, 0x8003, 0x8001, 0x8004, 0x8002, 0x8000, 0x8004, 0x8005, 0x8002,
    0x8005, 0x8006, 0x8002, 0x8006, 0x8007, 0x8002, 0x8007, 0x8008, 0x8002, 0x8008, 0x8009, 0x8002,
    0x8009, 0x800A, 0x8002, 0x800A, 0x800B, 0x8002, 0x800B, 0x800C, 0x8002, 0x800C, 0x800D, 0x8002,
    0x800D, 0x800E, 0x8002, 0x800E, 0x800F, 0x8002, 0x800F, 0x8010, 0x8002, 0x8010, 0x8011, 0x8002,
    0x8011, 0x8012, 0x8002, 0x8012, 0x8013, 0x8002, 0x8013, 0x8014, 0x8002, 0x8014, 0x8003, 0x8002,
};
/* Tommy Gun: the open front of the front grip (wood, texture coordinates by
 * position), and the drum's missing front face: its back face again, on
 * vertices of its own at the front rim. */
static const XboxVrGunVertex k_ts2_tommy_gap_p0s0_m2_v[] = {   /* the wood's run; texture coordinates by position */
    { 84, { -0.02324f, 0.00684f, 0.28711f }, { 0.1000f, 0.6476f } },
    { 95, { 0.01367f, -0.17773f, 0.43477f }, { 0.7139f, 0.1300f } },
    { 123, { 0.01367f, -0.16953f, 0.46074f }, { 0.7891f, 0.1823f } },
    { 124, { 0.01367f, -0.13262f, 0.46621f }, { 0.7767f, 0.3172f } },
    { 131, { 0.01367f, -0.02871f, 0.53184f }, { 0.9000f, 0.7423f } },
    { 133, { 0.01367f, -0.04922f, 0.50996f }, { 0.8475f, 0.6504f } },
    { 136, { 0.01367f, -0.06973f, 0.50586f }, { 0.8511f, 0.5744f } },
    { 138, { 0.01367f, -0.09023f, 0.48535f }, { 0.8030f, 0.4838f } },
    { 140, { 0.01367f, -0.11211f, 0.48262f }, { 0.8119f, 0.4042f } },
    { 159, { 0.02324f, 0.00684f, 0.53457f }, { 0.8800f, 0.8700f } },
    { 161, { 0.02324f, 0.00684f, 0.28711f }, { 0.1000f, 0.6476f } },
    { 167, { -0.01367f, -0.16953f, 0.46074f }, { 0.7891f, 0.1823f } },
    { 169, { -0.01367f, -0.13262f, 0.46621f }, { 0.7767f, 0.3172f } },
    { 171, { -0.01367f, -0.11211f, 0.48262f }, { 0.8119f, 0.4042f } },
    { 173, { -0.01367f, -0.09023f, 0.48535f }, { 0.8030f, 0.4838f } },
    { 174, { -0.01367f, -0.06973f, 0.50586f }, { 0.8511f, 0.5744f } },
    { 176, { -0.01367f, -0.04922f, 0.50996f }, { 0.8475f, 0.6504f } },
    { 181, { -0.01367f, -0.02871f, 0.53184f }, { 0.9000f, 0.7423f } },
    { 182, { -0.02324f, 0.00684f, 0.53457f }, { 0.8800f, 0.8700f } },
    { 192, { -0.01367f, -0.17773f, 0.43477f }, { 0.7139f, 0.1300f } },
};
static const uint16_t k_ts2_tommy_gap_p0s0_m2[] = {
    0x8012, 0x8009, 0x8000, 0x8009, 0x800A, 0x8000, 0x8012, 0x8011, 0x8009, 0x8011, 0x8004, 0x8009,
    0x8011, 0x8010, 0x8004, 0x8010, 0x8005, 0x8004, 0x8010, 0x800F, 0x8005, 0x800F, 0x8006, 0x8005,
    0x800F, 0x800E, 0x8006, 0x800E, 0x8007, 0x8006, 0x800E, 0x800D, 0x8007, 0x800D, 0x8008, 0x8007,
    0x800D, 0x800C, 0x8008, 0x800C, 0x8003, 0x8008, 0x800C, 0x800B, 0x8003, 0x800B, 0x8002, 0x8003,
    0x800B, 0x8013, 0x8002, 0x8013, 0x8001, 0x8002,
};
static const XboxVrGunVertex k_ts2_tommy_gap_p0s0_m1_v[] = {   /* the drum's back face (material 3 run) again at its front */
    { 712, { 0.03281f, -0.17090f, 0.25696f }, { 0.7287f, 0.1052f } },
    { 710, { 0.00000f, -0.17637f, 0.25696f }, { 0.7287f, 0.0631f } },
    { 711, { 0.00000f, -0.06562f, 0.24602f }, { -0.1071f, 0.1052f } },
    { 715, { 0.06152f, -0.15586f, 0.25696f }, { 0.7287f, 0.1472f } },
    { 714, { 0.00000f, -0.06562f, 0.24602f }, { -0.1071f, 0.1472f } },
    { 718, { 0.08477f, -0.13398f, 0.25696f }, { 0.7287f, 0.1893f } },
    { 717, { 0.00000f, -0.06562f, 0.24602f }, { -0.1071f, 0.1893f } },
    { 721, { 0.09980f, -0.10391f, 0.25696f }, { 0.7287f, 0.2314f } },
    { 720, { 0.00000f, -0.06562f, 0.24602f }, { -0.1071f, 0.2314f } },
    { 724, { 0.10527f, -0.07246f, 0.25696f }, { 0.7287f, 0.2735f } },
    { 723, { 0.00000f, -0.06562f, 0.24602f }, { -0.1071f, 0.2735f } },
    { 727, { 0.09980f, -0.03965f, 0.25696f }, { 0.7287f, 0.3156f } },
    { 726, { 0.00000f, -0.06562f, 0.24602f }, { -0.1071f, 0.3156f } },
    { 730, { 0.08477f, -0.01094f, 0.25696f }, { 0.7287f, 0.3577f } },
    { 729, { 0.00000f, -0.06562f, 0.24602f }, { -0.1071f, 0.3577f } },
    { 733, { 0.06152f, 0.01230f, 0.25696f }, { 0.7287f, 0.3998f } },
    { 732, { 0.00000f, -0.06562f, 0.24602f }, { -0.1071f, 0.3998f } },
    { 736, { 0.03281f, 0.02734f, 0.25696f }, { 0.7287f, 0.4418f } },
    { 735, { 0.00000f, -0.06562f, 0.24602f }, { -0.1071f, 0.4418f } },
    { 739, { 0.00000f, 0.03281f, 0.25696f }, { 0.7287f, 0.4839f } },
    { 738, { 0.00000f, -0.06562f, 0.24602f }, { -0.1071f, 0.4839f } },
    { 764, { -0.03281f, 0.02734f, 0.25696f }, { 0.7287f, 0.5260f } },
    { 768, { 0.00000f, -0.06562f, 0.24602f }, { -0.1071f, 0.5260f } },
    { 761, { -0.06152f, 0.01230f, 0.25696f }, { 0.7287f, 0.5681f } },
    { 765, { 0.00000f, -0.06562f, 0.24602f }, { -0.1071f, 0.5681f } },
    { 758, { -0.08477f, -0.01094f, 0.25696f }, { 0.7287f, 0.6102f } },
    { 762, { 0.00000f, -0.06562f, 0.24602f }, { -0.1071f, 0.6102f } },
    { 755, { -0.09980f, -0.03965f, 0.25696f }, { 0.7287f, 0.6523f } },
    { 759, { 0.00000f, -0.06562f, 0.24602f }, { -0.1071f, 0.6523f } },
    { 752, { -0.10527f, -0.07246f, 0.25696f }, { 0.7287f, 0.6943f } },
    { 756, { 0.00000f, -0.06562f, 0.24602f }, { -0.1071f, 0.6943f } },
    { 749, { -0.09980f, -0.10391f, 0.25696f }, { 0.7287f, 0.7364f } },
    { 753, { 0.00000f, -0.06562f, 0.24602f }, { -0.1071f, 0.7364f } },
    { 746, { -0.08477f, -0.13398f, 0.25696f }, { 0.7287f, 0.7785f } },
    { 750, { 0.00000f, -0.06562f, 0.24602f }, { -0.1071f, 0.7785f } },
    { 743, { -0.06152f, -0.15586f, 0.25696f }, { 0.7287f, 0.8206f } },
    { 747, { 0.00000f, -0.06562f, 0.24602f }, { -0.1071f, 0.8206f } },
    { 740, { -0.03281f, -0.17090f, 0.25696f }, { 0.7287f, 0.8627f } },
    { 744, { 0.00000f, -0.06562f, 0.24602f }, { -0.1071f, 0.8627f } },
    { 742, { 0.00000f, -0.17637f, 0.25696f }, { 0.7287f, 0.9048f } },
    { 741, { 0.00000f, -0.06562f, 0.24602f }, { -0.1071f, 0.9048f } },
};
static const uint16_t k_ts2_tommy_gap_p0s0_m1[] = {
    0x8000, 0x8002, 0x8001, 0x8003, 0x8004, 0x8000, 0x8005, 0x8006, 0x8003, 0x8007, 0x8008, 0x8005,
    0x8009, 0x800A, 0x8007, 0x800B, 0x800C, 0x8009, 0x800D, 0x800E, 0x800B, 0x800F, 0x8010, 0x800D,
    0x8011, 0x8012, 0x800F, 0x8013, 0x8014, 0x8011, 0x8015, 0x8016, 0x8013, 0x8017, 0x8018, 0x8015,
    0x8019, 0x801A, 0x8017, 0x801B, 0x801C, 0x8019, 0x801D, 0x801E, 0x801B, 0x801F, 0x8020, 0x801D,
    0x8021, 0x8022, 0x801F, 0x8023, 0x8024, 0x8021, 0x8025, 0x8026, 0x8023, 0x8027, 0x8028, 0x8025,
};
/* Luger: the slot in the frame's underside above the trigger. */
static const uint16_t k_ts2_luger_gap_p0s0_m5[] = {   /* piece 0 section 0, material 5 run */
    437, 100, 101,
};
static const uint16_t k_ts2_luger_gap_p0s0_m2[] = {   /* piece 0 section 0, material 2 run */
    368, 101, 369, 368, 437, 101, 437, 322, 294, 368, 212, 437, 212, 321, 437,
    212, 211, 321, 211, 319, 321, 211, 216, 319, 216, 313, 319, 216, 219, 313,
    219, 314, 313,
};
/* Fire Extinguisher: the tank's missing bottom, and the openings round the valve. */
static const uint16_t k_ts2_fireext_gap_p0s0_m3[] = {   /* piece 0 section 0, material 3 run */
    1, 5, 28, 5, 18, 28, 50, 46, 30, 46, 42, 30, 42, 38, 30,
    38, 34, 30,
};
static const uint16_t k_ts2_fireext_gap_p0s0_m1[] = {   /* piece 0 section 0, material 1 run */
    606, 602, 604, 606, 608, 602, 608, 610, 602, 610, 568, 602, 568, 570, 602,
    570, 572, 602, 572, 574, 602, 574, 576, 602, 576, 578, 602, 578, 580, 602,
    580, 582, 602, 582, 584, 602, 584, 594, 602, 594, 596, 602, 596, 598, 602,
    598, 600, 602, 584, 586, 594, 586, 588, 594, 588, 590, 594, 590, 592, 594,
    610, 612, 568, 612, 614, 568, 666, 668, 682, 668, 621, 682, 621, 619, 682,
    619, 617, 682, 617, 550, 682, 550, 552, 682, 552, 913, 682, 913, 911, 682,
    911, 909, 682, 909, 907, 682, 907, 876, 682, 876, 878, 682, 878, 837, 682,
    837, 813, 682, 813, 811, 682, 811, 809, 682, 809, 779, 682, 779, 777, 682,
    777, 725, 682, 725, 723, 682, 723, 721, 682, 721, 719, 682,
};
/* Soviet S47: the handguard's open front round the barrel, its two rims at the
 * gas block, and the shoulder where the grenade tube leaves its ribbed body. */
static const uint16_t k_ts2_s47_gap_p0s0_m1[] = {   /* piece 0 section 0, material 1 run */
    233, 823, 231, 231, 827, 229, 229, 829, 227, 227, 833, 225, 225, 835, 223,
    223, 839, 221, 221, 841, 219, 219, 813, 217, 217, 817, 235, 235, 819, 233,
};
static const uint16_t k_ts2_s47_gap_p0s0_m3[] = {   /* piece 0 section 0, material 3 run */
    576, 578, 572, 578, 580, 572, 580, 584, 572, 584, 586, 572, 582, 581, 571,
    581, 579, 571, 579, 574, 571, 574, 573, 571,
};
static const uint16_t k_ts2_s47_gap_p0s0_m2[] = {   /* piece 0 section 0, material 2 run */
    233, 819, 821, 233, 821, 823, 231, 823, 825, 231, 825, 827, 229, 827, 829,
    227, 829, 831, 227, 831, 833, 225, 833, 835, 223, 835, 837, 223, 837, 839,
    221, 839, 841, 219, 841, 843, 219, 843, 813, 217, 813, 815, 217, 815, 817,
    235, 817, 819,
};
static const uint16_t k_ts2_s47_gap_p0s0_m4[] = {   /* piece 0 section 0, material 4 run */
    1077, 1095, 1078, 1095, 1093, 1078, 1077, 1079, 1095, 1079, 1088, 1095, 1079, 1082, 1088,
    1082, 1090, 1088, 1082, 1083, 1090, 1083, 1043, 1090, 1043, 1041, 1090, 1041, 939, 1090,
    939, 1098, 1090, 939, 947, 1098, 947, 981, 1098, 981, 990, 1098, 990, 993, 1098,
    993, 1004, 1098, 1004, 1036, 1098, 1036, 1133, 1098, 1004, 1002, 1036, 1002, 1145, 1036,
};

static void ts2_gun_faces(void)
{
#define TS2_N(a) ((uint32_t)(sizeof(a) / sizeof((a)[0])))
    /* Key: FNV-1a of the run's face list taken relative to its first index,
     * its count and its first three indices (xbox_vr_add_gun_faces). */
    xbox_vr_add_gun_faces(0xDFCB045Fu, 1650u, 1321, 1319, 1320, 0,
                          k_ts2_sniper_grip_receiver, TS2_N(k_ts2_sniper_grip_receiver));
    xbox_vr_add_gun_faces(0x7DE454CFu, 261u, 1548, 1549, 1550, 0,
                          k_ts2_sniper_grip_stock, TS2_N(k_ts2_sniper_grip_stock));
    xbox_vr_add_gun_faces(0x935273E9u, 288u, 1808, 1806, 1807, 0,
                          k_ts2_sniper_grip_grip, TS2_N(k_ts2_sniper_grip_grip));
    /* The other guns' grips. The covers that bridge a grip's two wooden sides
     * (the Revolver's, both Lugers' material 1, the Tommy Gun's material 2 and
     * its front grip's) are meshes in the wood's own run: their rims' corners
     * sit on the wood texture's dark top and bottom edge, so on the rim's own
     * vertices they were black patches that read as holes. On vertices of
     * their own they take texture coordinates by position, off those edges. */
    xbox_vr_add_gun_mesh(0x270D0D65u, 174u, 1063, 1014, 1018, 0, 1, 3,
                         k_ts2_magnum_grip_v, TS2_N(k_ts2_magnum_grip_v), k_ts2_magnum_grip, TS2_N(k_ts2_magnum_grip));
    xbox_vr_add_gun_mesh(0xA642AF1Fu, 72u, 472, 473, 474, 0, 1, 3,
                         k_ts2_luger_grip_m1_v, TS2_N(k_ts2_luger_grip_m1_v), k_ts2_luger_grip_m1, TS2_N(k_ts2_luger_grip_m1));
    xbox_vr_add_gun_faces(0x91EAE76Cu, 441u, 362, 360, 361, 0,
                          k_ts2_luger_grip_m2, TS2_N(k_ts2_luger_grip_m2));
    xbox_vr_add_gun_faces(0x88E70D0Eu, 318u, 53, 54, 55, 0,
                          k_ts2_luger_grip_m5, TS2_N(k_ts2_luger_grip_m5));
    xbox_vr_add_gun_mesh(0x40402A6Du, 72u, 556, 554, 555, 0, 1, 3,
                         k_ts2_sluger_grip_m1_v, TS2_N(k_ts2_sluger_grip_m1_v), k_ts2_sluger_grip_m1, TS2_N(k_ts2_sluger_grip_m1));
    xbox_vr_add_gun_faces(0xC55DF148u, 441u, 426, 424, 425, 0,
                          k_ts2_sluger_grip_m2, TS2_N(k_ts2_sluger_grip_m2));
    xbox_vr_add_gun_faces(0xFBF00B55u, 318u, 5, 6, 7, 0,
                          k_ts2_sluger_grip_m5, TS2_N(k_ts2_sluger_grip_m5));
    xbox_vr_add_gun_mesh(0x43D579BBu, 402u, 23, 24, 25, 0, 1, 3,
                         k_ts2_tommy_grip_m2_v, TS2_N(k_ts2_tommy_grip_m2_v), k_ts2_tommy_grip_m2, TS2_N(k_ts2_tommy_grip_m2));
    xbox_vr_add_gun_faces(0x24C9CBA5u, 1023u, 664, 662, 663, 0,
                          k_ts2_tommy_grip_m3, TS2_N(k_ts2_tommy_grip_m3));
    xbox_vr_add_gun_faces(0x780C1416u, 498u, 1139, 1112, 1092, 0,
                          k_ts2_s47_grip_m4, TS2_N(k_ts2_s47_grip_m4));
    xbox_vr_add_gun_faces(0x9238BC87u, 534u, 781, 880, 881, 0,
                          k_ts2_s47_grip_m2, TS2_N(k_ts2_s47_grip_m2));
    xbox_vr_add_gun_faces(0x40303D1Bu, 618u, 700, 701, 702, 0,
                          k_ts2_sbp90_grip_m1, TS2_N(k_ts2_sbp90_grip_m1));
    xbox_vr_add_gun_faces(0xF071E314u, 1395u, 235, 125, 126, 0,
                          k_ts2_sbp90_grip_m5, TS2_N(k_ts2_sbp90_grip_m5));
    xbox_vr_add_gun_faces(0x411578D2u, 192u, 770, 768, 680, 0,
                          k_ts2_t12_grip_m2, TS2_N(k_ts2_t12_grip_m2));
    xbox_vr_add_gun_faces(0x5B3FC09Fu, 1239u, 579, 577, 578, 0,
                          k_ts2_t12_grip_m5, TS2_N(k_ts2_t12_grip_m5));
    xbox_vr_add_gun_faces(0xEFA746EFu, 606u, 271, 400, 401, 0,
                          k_ts2_laser_grip_m6, TS2_N(k_ts2_laser_grip_m6));
    xbox_vr_add_gun_faces(0xB3A025BCu, 72u, 18, 19, 20, XBOX_VR_GUN_FACES_WHOLE_DRAW,
                          k_ts2_minigun_handle_back, TS2_N(k_ts2_minigun_handle_back));
    /* The Temporal Uplink's back. */
    xbox_vr_add_gun_mesh(0x7CDD4947u, 102u, 679, 680, 681, 0, 1, 3,
                         k_ts2_uplink_back_v, TS2_N(k_ts2_uplink_back_v), k_ts2_uplink_back, TS2_N(k_ts2_uplink_back));
    /* The barrels. */
    xbox_vr_add_gun_mesh(0x24C9CBA5u, 1023u, 664, 662, 663, XBOX_VR_GUN_FACES_DARK, 1, 3,
                         k_ts2_tommy_bore_p0s0_v, TS2_N(k_ts2_tommy_bore_p0s0_v), k_ts2_tommy_bore_p0s0, TS2_N(k_ts2_tommy_bore_p0s0));
    xbox_vr_add_gun_mesh(0x50E4EC86u, 1410u, 214, 594, 595, XBOX_VR_GUN_FACES_DARK, 1, 3,
                         k_ts2_minigun_bore_p0s0_v, TS2_N(k_ts2_minigun_bore_p0s0_v), k_ts2_minigun_bore_p0s0, TS2_N(k_ts2_minigun_bore_p0s0));
    xbox_vr_add_gun_mesh(0x7F7E0C54u, 432u, 18, 20, 19, XBOX_VR_GUN_FACES_DARK, 1, 3,
                         k_ts2_minigun_bore_p1s0_v, TS2_N(k_ts2_minigun_bore_p1s0_v), k_ts2_minigun_bore_p1s0, TS2_N(k_ts2_minigun_bore_p1s0));
    xbox_vr_add_gun_mesh(0x5B18D216u, 1806u, 771, 769, 770, XBOX_VR_GUN_FACES_DARK, 1, 3,
                         k_ts2_magnum_bore_p0s0_v, TS2_N(k_ts2_magnum_bore_p0s0_v), k_ts2_magnum_bore_p0s0, TS2_N(k_ts2_magnum_bore_p0s0));
    xbox_vr_add_gun_faces(0x213D6C3Bu, 120u, 198, 145, 197, 0,
                          k_ts2_luger_muzzle_p4s0_m3, TS2_N(k_ts2_luger_muzzle_p4s0_m3));
    xbox_vr_add_gun_mesh(0x63CB0F41u, 72u, 0, 2, 1, XBOX_VR_GUN_FACES_DARK, 1, 3,
                         k_ts2_luger_bore_p5s0_v, TS2_N(k_ts2_luger_bore_p5s0_v), k_ts2_luger_bore_p5s0, TS2_N(k_ts2_luger_bore_p5s0));
    xbox_vr_add_gun_faces(0x5EB7F00Du, 144u, 12, 13, 14, 0,
                          k_ts2_sluger_muzzle_p5s0_m2, TS2_N(k_ts2_sluger_muzzle_p5s0_m2));
    xbox_vr_add_gun_mesh(0x5EB7F00Du, 144u, 12, 13, 14, XBOX_VR_GUN_FACES_DARK, 1, 3,
                         k_ts2_sluger_bore_p5s0_v, TS2_N(k_ts2_sluger_bore_p5s0_v), k_ts2_sluger_bore_p5s0, TS2_N(k_ts2_sluger_bore_p5s0));
    xbox_vr_add_gun_mesh(0xDFCB045Fu, 1650u, 1321, 1319, 1320, XBOX_VR_GUN_FACES_DARK, 1, 3,
                         k_ts2_sniper_bore_p0s0_v, TS2_N(k_ts2_sniper_bore_p0s0_v), k_ts2_sniper_bore_p0s0, TS2_N(k_ts2_sniper_bore_p0s0));
    xbox_vr_add_gun_mesh(0xF071E314u, 1395u, 235, 125, 126, XBOX_VR_GUN_FACES_DARK, 1, 3,
                         k_ts2_sbp90_bore_p0s0_v, TS2_N(k_ts2_sbp90_bore_p0s0_v), k_ts2_sbp90_bore_p0s0, TS2_N(k_ts2_sbp90_bore_p0s0));
    xbox_vr_add_gun_faces(0x28481330u, 228u, 32, 33, 34, 0,
                          k_ts2_laser_muzzle_p0s0_m2, TS2_N(k_ts2_laser_muzzle_p0s0_m2));
    xbox_vr_add_gun_mesh(0x6E2120D5u, 1158u, 948, 946, 947, XBOX_VR_GUN_FACES_DARK, 1, 3,
                         k_ts2_laser_bore_p0s0_v, TS2_N(k_ts2_laser_bore_p0s0_v), k_ts2_laser_bore_p0s0, TS2_N(k_ts2_laser_bore_p0s0));
    xbox_vr_add_gun_faces(0x3C947349u, 654u, 0, 1, 2, 0,
                          k_ts2_shotgun_muzzle_p3s0_m2, TS2_N(k_ts2_shotgun_muzzle_p3s0_m2));
    xbox_vr_add_gun_mesh(0x3C947349u, 654u, 0, 1, 2, XBOX_VR_GUN_FACES_DARK, 1, 3,
                         k_ts2_shotgun_bore_p3s0_v, TS2_N(k_ts2_shotgun_bore_p3s0_v), k_ts2_shotgun_bore_p3s0, TS2_N(k_ts2_shotgun_bore_p3s0));
    xbox_vr_add_gun_faces(0x5B3FC09Fu, 1239u, 579, 577, 578, 0,
                          k_ts2_t12_muzzle_p0s0_m5, TS2_N(k_ts2_t12_muzzle_p0s0_m5));
    xbox_vr_add_gun_mesh(0x5B3FC09Fu, 1239u, 579, 577, 578, XBOX_VR_GUN_FACES_DARK, 1, 3,
                         k_ts2_t12_bore_p0s0_v, TS2_N(k_ts2_t12_bore_p0s0_v), k_ts2_t12_bore_p0s0, TS2_N(k_ts2_t12_bore_p0s0));
    xbox_vr_add_gun_mesh(0x2E544AD9u, 582u, 269, 267, 268, XBOX_VR_GUN_FACES_DARK, 1, 3,
                         k_ts2_s47_bore_p0s0_v, TS2_N(k_ts2_s47_bore_p0s0_v), k_ts2_s47_bore_p0s0, TS2_N(k_ts2_s47_bore_p0s0));
    xbox_vr_add_gun_faces(0x52B554F5u, 1215u, 562, 560, 561, 0,
                          k_ts2_vintage_muzzle_p0s0_m1, TS2_N(k_ts2_vintage_muzzle_p0s0_m1));
    xbox_vr_add_gun_mesh(0x52B554F5u, 1215u, 562, 560, 561, XBOX_VR_GUN_FACES_DARK, 1, 3,
                         k_ts2_vintage_bore_p0s0_v, TS2_N(k_ts2_vintage_bore_p0s0_v), k_ts2_vintage_bore_p0s0, TS2_N(k_ts2_vintage_bore_p0s0));
    xbox_vr_add_gun_mesh(0x4A29A973u, 1104u, 742, 740, 741, XBOX_VR_GUN_FACES_DARK, 1, 3,
                         k_ts2_plasma_bore_p0s0_v, TS2_N(k_ts2_plasma_bore_p0s0_v), k_ts2_plasma_bore_p0s0, TS2_N(k_ts2_plasma_bore_p0s0));
    xbox_vr_add_gun_mesh(0xCC54A88Au, 1113u, 444, 442, 443, XBOX_VR_GUN_FACES_DARK, 1, 3,
                         k_ts2_flamer_bore_p0s0_v, TS2_N(k_ts2_flamer_bore_p0s0_v), k_ts2_flamer_bore_p0s0, TS2_N(k_ts2_flamer_bore_p0s0));
    xbox_vr_add_gun_mesh(0x373FBD18u, 864u, 636, 637, 638, XBOX_VR_GUN_FACES_DARK, 1, 3,
                         k_ts2_fireext_bore_p0s0_v, TS2_N(k_ts2_fireext_bore_p0s0_v), k_ts2_fireext_bore_p0s0, TS2_N(k_ts2_fireext_bore_p0s0));
    /* More openings: grips, the Fire Extinguisher's tank, round the S47's barrel. */
    xbox_vr_add_gun_faces(0x5B18D216u, 1806u, 771, 769, 770, 0,
                          k_ts2_magnum_gap_p0s0_m1, TS2_N(k_ts2_magnum_gap_p0s0_m1));
    xbox_vr_add_gun_faces(0xB1C5E379u, 114u, 880, 881, 882, 0,
                          k_ts2_magnum_gap_p0s0_m2, TS2_N(k_ts2_magnum_gap_p0s0_m2));
    xbox_vr_add_gun_mesh(0x841D56B9u, 60u, 73, 75, 46, 0, 1, 3,
                         k_ts2_magnum_gap_p2s0_m1_v, TS2_N(k_ts2_magnum_gap_p2s0_m1_v), k_ts2_magnum_gap_p2s0_m1, TS2_N(k_ts2_magnum_gap_p2s0_m1));
    xbox_vr_add_gun_mesh(0x43D579BBu, 402u, 23, 24, 25, 0, 1, 3,
                         k_ts2_tommy_gap_p0s0_m2_v, TS2_N(k_ts2_tommy_gap_p0s0_m2_v), k_ts2_tommy_gap_p0s0_m2, TS2_N(k_ts2_tommy_gap_p0s0_m2));
    xbox_vr_add_gun_mesh(0x24C9CBA5u, 1023u, 664, 662, 663, 0, 1, 3,
                         k_ts2_tommy_gap_p0s0_m1_v, TS2_N(k_ts2_tommy_gap_p0s0_m1_v), k_ts2_tommy_gap_p0s0_m1, TS2_N(k_ts2_tommy_gap_p0s0_m1));
    xbox_vr_add_gun_faces(0x88E70D0Eu, 318u, 53, 54, 55, 0,
                          k_ts2_luger_gap_p0s0_m5, TS2_N(k_ts2_luger_gap_p0s0_m5));
    xbox_vr_add_gun_faces(0x91EAE76Cu, 441u, 362, 360, 361, 0,
                          k_ts2_luger_gap_p0s0_m2, TS2_N(k_ts2_luger_gap_p0s0_m2));
    xbox_vr_add_gun_faces(0x42D88782u, 498u, 278, 276, 277, 0,
                          k_ts2_fireext_gap_p0s0_m3, TS2_N(k_ts2_fireext_gap_p0s0_m3));
    xbox_vr_add_gun_faces(0x373FBD18u, 864u, 636, 637, 638, 0,
                          k_ts2_fireext_gap_p0s0_m1, TS2_N(k_ts2_fireext_gap_p0s0_m1));
    xbox_vr_add_gun_faces(0x2E544AD9u, 582u, 269, 267, 268, 0,
                          k_ts2_s47_gap_p0s0_m1, TS2_N(k_ts2_s47_gap_p0s0_m1));
    xbox_vr_add_gun_faces(0xB7D9254Eu, 552u, 590, 588, 589, 0,
                          k_ts2_s47_gap_p0s0_m3, TS2_N(k_ts2_s47_gap_p0s0_m3));
    xbox_vr_add_gun_faces(0x9238BC87u, 534u, 781, 880, 881, 0,
                          k_ts2_s47_gap_p0s0_m2, TS2_N(k_ts2_s47_gap_p0s0_m2));
    xbox_vr_add_gun_faces(0x780C1416u, 498u, 1139, 1112, 1092, 0,
                          k_ts2_s47_gap_p0s0_m4, TS2_N(k_ts2_s47_gap_p0s0_m4));
#undef TS2_N
}

/*
 * "VR" under the front end's logo. The logo (textures/misc/ts2newlogo.xbt,
 * 512x256 A8R8G8B8 swizzled, two levels) and the light drawn behind it
 * (ts2glow.xbt, the same size, ten levels) are the same bytes in
 * arcade/l_101, l_103 and l_105.pak. As either is uploaded to the host
 * (xbox_hle_set_texture_edit), the port's own lettering and its halo
 * (src/ts2_logo_vr.h, drawn by scripts/make_logo_vr.py) are laid over the
 * host's copy, in the band under the logo's 2 that the logo leaves empty;
 * the guest's bytes stay the disc's. A texture is known by its format,
 * size, levels and a hash of its texels, so nothing else is touched and a
 * disc whose logo differs is left as it is. Both textures hold colour
 * already multiplied by alpha (measured: the logo's edge texels darken
 * with their alpha), so the lettering goes over as premultiplied colour,
 * and the glow is white light (grey equal to alpha). Wherever the game
 * draws this logo -- the title screen, the menus' headers -- it shows.
 * RECOMP_TS2_LOGO_VR=0 leaves the logo as the disc has it.
 */
#include "ts2_logo_vr.h"

typedef const void *(*Ts2TextureEditFn)(uint32_t format, uint32_t width, uint32_t height,
                                        uint32_t levels, const void *texels, uint32_t bytes);
extern void xbox_hle_set_texture_edit(Ts2TextureEditFn fn);   /* xboxrecomp hle_d3d8_texture.c */

enum {
    TS2_LOGO_W = 512, TS2_LOGO_H = 256,
    TS2_XFMT_A8R8G8B8 = 0x06,             /* swizzled */
    TS2_LOGO_LEVELS = 2, TS2_GLOW_LEVELS = 10,
    TS2_LOGO_BYTES = 655360, TS2_GLOW_BYTES = 699052   /* the files' sizes less their 128-byte headers */
};
/* FNV-1a, 64-bit, of each file's texels (from byte 128 to the end). */
#define TS2_LOGO_FNV 0x5FE7221F4FBE670BULL
#define TS2_GLOW_FNV 0x6BA666F2BEAF86F8ULL

static uint64_t ts2_fnv64(const unsigned char *p, uint32_t n)
{
    uint64_t h = 0xCBF29CE484222325ULL;
    uint32_t i;

    for (i = 0; i < n; i++)
        h = (h ^ p[i]) * 0x100000001B3ULL;
    return h;
}

/* Where texel (x, y) of a w x h swizzled level sits: the bits of x and y
 * dealt alternately from the bottom, x first, until the shorter side's run
 * out (tools/ts2xbt.py, swizzle_table). */
static uint32_t ts2_swizzled(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    uint32_t at = 0, bit = 1, out = 1;

    while (bit < w || bit < h) {
        if (bit < w) {
            if (x & bit)
                at |= out;
            out <<= 1;
        }
        if (bit < h) {
            if (y & bit)
                at |= out;
            out <<= 1;
        }
        bit <<= 1;
    }
    return at;
}

/* Lays an image drawn at level 0's scale -- RGBA premultiplied, or alpha
 * alone as white light -- over every level of a 512x256 swizzled A8R8G8B8
 * chain, each level's texel taking the average of the image over the
 * level-0 square it covers. */
static void ts2_logo_lay(unsigned char *chain, uint32_t levels, const unsigned char *img,
                         int alpha_only, int ix, int iy, int iw, int ih)
{
    uint32_t l, at = 0;

    for (l = 0; l < levels; l++) {
        uint32_t w = TS2_LOGO_W >> l ? TS2_LOGO_W >> l : 1;
        uint32_t h = TS2_LOGO_H >> l ? TS2_LOGO_H >> l : 1;
        int s = 1 << l, x, y;

        for (y = iy / s; y * s < iy + ih && y < (int)h; y++)
            for (x = ix / s; x * s < ix + iw && x < (int)w; x++) {
                uint32_t sum[4] = { 0, 0, 0, 0 }, area = (uint32_t)s * (uint32_t)s, k;
                int px0 = x * s - ix, py0 = y * s - iy, px, py;
                unsigned char *t;

                for (py = py0 < 0 ? 0 : py0; py < py0 + s && py < ih; py++)
                    for (px = px0 < 0 ? 0 : px0; px < px0 + s && px < iw; px++) {
                        if (alpha_only) {
                            uint32_t a = img[py * iw + px];
                            sum[0] += a; sum[1] += a; sum[2] += a; sum[3] += a;
                        } else {
                            const unsigned char *q = img + 4 * (py * iw + px);   /* R, G, B, A */
                            sum[0] += q[2]; sum[1] += q[1]; sum[2] += q[0]; sum[3] += q[3];
                        }
                    }
                if (!sum[3])
                    continue;
                t = chain + at + 4u * ts2_swizzled((uint32_t)x, (uint32_t)y, w, h);   /* B, G, R, A */
                {
                    uint32_t la = (sum[3] + area / 2) / area;
                    for (k = 0; k < 4; k++) {
                        uint32_t lc = (sum[k] + area / 2) / area;
                        uint32_t v = lc + (t[k] * (255u - la) + 127u) / 255u;
                        t[k] = (unsigned char)(v > 255u ? 255u : v);
                    }
                }
            }
        at += w * h * 4u;
    }
}

static const void *ts2_logo_edit(uint32_t format, uint32_t width, uint32_t height,
                                 uint32_t levels, const void *texels, uint32_t bytes)
{
    static unsigned char *made[2];
    static int refused[2];
    int glow;

    if (format != TS2_XFMT_A8R8G8B8 || width != TS2_LOGO_W || height != TS2_LOGO_H)
        return NULL;
    if (levels == TS2_LOGO_LEVELS && bytes == TS2_LOGO_BYTES)
        glow = 0;
    else if (levels == TS2_GLOW_LEVELS && bytes == TS2_GLOW_BYTES)
        glow = 1;
    else
        return NULL;
    if (refused[glow] ||
        ts2_fnv64((const unsigned char *)texels, bytes) != (glow ? TS2_GLOW_FNV : TS2_LOGO_FNV))
        return NULL;
    if (!made[glow]) {
        made[glow] = (unsigned char *)malloc(bytes);
        if (!made[glow]) {
            refused[glow] = 1;
            return NULL;
        }
        memcpy(made[glow], texels, bytes);
        if (glow)
            ts2_logo_lay(made[glow], levels, k_ts2_logo_vr_halo, 1, TS2_LOGO_VR_HALO_X,
                         TS2_LOGO_VR_HALO_Y, TS2_LOGO_VR_HALO_W, TS2_LOGO_VR_HALO_H);
        else
            ts2_logo_lay(made[glow], levels, k_ts2_logo_vr, 0, TS2_LOGO_VR_X, TS2_LOGO_VR_Y,
                         TS2_LOGO_VR_W, TS2_LOGO_VR_H);
        fprintf(stderr, "[TS2] title logo: \"VR\" laid under the %s (%s)\n",
                glow ? "logo's light" : "logo", glow ? "ts2glow.xbt" : "ts2newlogo.xbt");
    }
    return made[glow];
}

static void ts2_logo_vr_init(void)
{
    const char *s = getenv("RECOMP_TS2_LOGO_VR");

    if (s && *s == '0') {
        fprintf(stderr, "[TS2] title logo: as the disc has it (RECOMP_TS2_LOGO_VR=0)\n");
        return;
    }
    xbox_hle_set_texture_edit(ts2_logo_edit);
}

static void ts2_present(void (*present)(void))
{
    static int interp_said;

    if (!interp_said) {
        interp_said = 1;
        xbox_D3D8SetInterpRegisters(60, 64, 12);
        ts2_gun_faces();
        ts2_logo_vr_init();
    }
    present();
    ts2_vr_frame();
    {
        /* RECOMP_TS2_TICK_LOG=1 (research): once a second, how far the
         * game's clock (0x004AD6A8, advanced by each frame's ticks at
         * 0x0034889C; USA) moved against the frames drawn and the wall
         * clock. 60 a second is the console's speed whatever the frame
         * rate; more is the world running fast. */
        static int on = -1;
        static double t0;
        static uint32_t c0, frames;
        if (on < 0) {
            const char *v = getenv("RECOMP_TS2_TICK_LOG");
            on = v && *v && strcmp(v, "0") != 0;
        }
        if (on) {
            struct timespec ts;
            double t;
            uint32_t c = *(volatile uint32_t *)((uintptr_t)0x004AD6A8u + g_xbox_mem_offset);
            timespec_get(&ts, TIME_UTC);
            t = (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
            frames++;
            if (t0 == 0.0) {
                t0 = t;
                c0 = c;
                frames = 0;
            } else if (t - t0 >= 1.0) {
                fprintf(stderr, "[TS2] clock: %.1f ticks a second over %u frames (%.0f fps), "
                        "last frame %u tick(s)\n", (double)(c - c0) / (t - t0), frames,
                        frames / (t - t0), *(volatile uint32_t *)((uintptr_t)0x0034889Cu + g_xbox_mem_offset));
                t0 = t;
                c0 = c;
                frames = 0;
            }
        }
    }
    /* A security camera's view in VR is laid out 4:3, as on the console:
     * the virtual screen is 4:3, and widened its monitor frame left a strip
     * of the picture showing at the edge. */
    xbox_D3D8SetWideFrames((ts2_menus_wide() ||
                            (g_ts2_frame_camera && !g_ts2_frame_front_end)) &&
                           !(xbox_vr_enabled() && (g_ts2_frame_seccam || g_ts2_seccam)));
    /* VR: a level (playing, and its in-engine cutscenes) in stereo; the
     * front end and loading screens on the virtual screen. Decided as the
     * widescreen shape is, from the frame just finished. */
    /* A security camera's view (a monitor's frame drawn round the camera's
     * picture) is not the player's: in VR it is on the virtual screen,
     * dark all round, at the game's own field of view (ts2_vr_playing). */
    if (g_ts2_frame_seccam && !g_ts2_seccam && xbox_vr_enabled())
        ts2_vr_note_framed_view();
    if (xbox_vr_enabled())
        ts2_vr_note_state();
    if (g_ts2_frame_pause_menu)
        g_ts2_pause_menu = 3;
    else if (g_ts2_pause_menu > 0)
        g_ts2_pause_menu--;
    if (g_ts2_frame_seccam)
        g_ts2_seccam = 2;
    else if (g_ts2_seccam > 0)
        g_ts2_seccam--;
    if (g_ts2_vr_scene > 0)
        g_ts2_vr_scene--;
    g_ts2_hud_frame++;
    if (xbox_vr_enabled()) {
        int stereo = g_ts2_frame_camera && !g_ts2_frame_front_end && ts2_vr_stereo_now();
        xbox_vr_set_mode(stereo ? XBOX_VR_MODE_STEREO : XBOX_VR_MODE_SCREEN);
        /* The pause menu over the world in stereo (a network game's):
         * the controllers drive it, the guns stay where the game draws
         * them (g_ts2_pause_menu). */
        xbox_vr_set_title_menu(stereo && g_ts2_pause_menu > 0);
        /* On the virtual screen the left stick is the d-pad: the front
         * end takes either, and MapMaker's Beginner/Advanced and the
         * handheld's games take only the d-pad. Not on a security camera's
         * view, which may be looked about with the stick. */
        xbox_vr_set_screen_dpad(!stereo && !g_ts2_seccam);
    }
    /* VR's own lights: the light tests answered as all seen (twenty points,
     * the game's own count), the depth test doing the hiding. */
    xbox_D3D8SetVisibilityAnswer(ts2_vr_own() ? 20u : 0u);
    g_ts2_frame_camera = g_ts2_frame_front_end = g_ts2_frame_seccam = g_ts2_frame_pause_menu = 0;
    ts2_mm_dump();
    ts2_mapgen_poll();
    ts2_cheats_frame();
    ts2_options_poll();
    ts2_rooms_frame();
}

/* ── TimeSplitters 2 in VR (xboxrecomp src/vr, include/xbox_vr.h) ──────
 *
 * What the toolkit cannot know about this game:
 *
 *   - which frames are a level (ts2_present above): stereo there, the
 *     virtual screen for the front end;
 *   - the camera's field of view, which is also what the game culls by
 *     (ts2_camera_setup above): wide in VR, so turning the head does not
 *     find the world cut away. RECOMP_TS2_VR_CULL_FOV / ts2_vr_cull_fov,
 *     degrees, default 140: the camera follows the head's turn and tilt
 *     (ts2_vr_head_view), not its roll, so the square it culls for has to
 *     hold a Quest 3's eyes (about 110 by 96 degrees) rolled -- 61 degrees
 *     each side at the corners -- and a few degrees of the head's turn
 *     while a frame is drawn. It was 170, from when the camera was turned
 *     only by the stick; 140 costs 3-4% less on the CPU (measured on the
 *     PC, uncapped Chicago: 170 3.32 ms a frame, 120 3.13);
 *   - which 2D is the HUD, which the renderer shows on its own panel: the
 *     call-site placement table (k_ts2_ui_places) is used in VR whether or
 *     not widescreen is on, and the sites in each release's
 *     k_ts2_vr_hidden are not drawn at all (the crosshair, which the gun's
 *     own aim replaces, and the sprites the game projects to the screen
 *     itself, which would sit flat on the view in stereo).
 *   - the game's size: units in a metre, for the eyes' separation, the
 *     head's movement and the hands.
 */
extern const uint32_t k_ts2_vr_hidden[];
extern const uint32_t k_ts2_vr_reticle[];  /* the game's aim reticle (not drawn in VR) */
extern const uint32_t k_ts2_vr_hud[];
/* VR: the glows of lights (and of a muzzle's flash): sprites the game
 * places at a light's point on the screen itself and draws with no depth
 * (0.001, the depth test off), sized in pixels for its own camera. Flat on
 * the view in stereo they sat where the 170-degree camera had crowded them,
 * twenty times towards the middle. XBOX_D3D8_2D_GLOW puts each back along
 * its ray at its own size; each release's list, in overrides.inc. */
extern const uint32_t k_ts2_vr_glow[];

/* The eye is 1.62 units above the feet (player+0xFC against +0xF0,
 * docs/vr/ts2-game-hooks.md): a unit is a metre. */
#define TS2_VR_UNITS_PER_METRE 1.0f

/* Weapons drawn too large in the hand in VR, each with a size of its own
 * on the DEVELOPER page (the Soviet S47 is far too large; how much smaller
 * is not known yet): 1 as the game draws it. Applied to each hand by the
 * weapon in it (ts2_vr_gun_sizes). */
static struct { int weapon; const char *label; float size; } g_ts2_vr_gun_size[] = {
    { 10, "S47 RIFLE SIZE", 1.0f },       /* single and pair */
};

static float ts2_vr_cull_fov(void)
{
    static float fov;

    if (fov == 0.0f) {
        const char *v = recomp_config_lookup("RECOMP_TS2_VR_CULL_FOV", "ts2_vr_cull_fov");
        fov = v && *v ? (float)atof(v) : 140.0f;
        if (!(fov >= 60.0f && fov <= 178.0f))
            fov = 140.0f;
        xbox_vr_set_world_scale(TS2_VR_UNITS_PER_METRE);
        /* In the VR menu too, for testing: 60 is the game's own camera. */
        xbox_vr_menu_option("VIEW WIDTH", &fov, 60.0f, 170.0f, 10.0f);
        xbox_vr_menu_option("GLOW SIZE", &g_ts2_vr_glow_size, 0.5f, 4.0f, 0.25f);
        fprintf(stderr, "[TS2-VR] the camera culls for a %.0f degree view\n", (double)fov);
    }
    return fov;
}

static int ts2_vr_in(const uint32_t *list, uint32_t site)
{
    int i;

    for (i = 0; list[i]; i++)
        if (list[i] == site)
            return 1;
    return 0;
}

/* Stereo is for play only. The front end, the in-engine cutscenes and the
 * Start menu are shown on the virtual screen, as GoldenEye VR shows its
 * menus and cutscenes: a cutscene's camera is the director's, not the
 * player's head, and its close-ups (skinned faces with more bones than
 * the matrices the eyes are given) came out distorted; the Start menu's
 * 2D sat flat on both eyes over the 3D, at the wrong depth. */
static int ts2_vr_playing(void);

static int ts2_vr_cutscene_fp(void);       /* a cutscene shown first person (ts2_vr_cutscene_camera) */
static int ts2_vr_cutscenes_mode(void);    /* CUTSCENES' choice, its row made at the start */
static int ts2_vr_throwing_by_hand(void);  /* THROWING's choice, the same */
static int ts2_vr_reload_per_gun(void);    /* TWO-GUN RELOAD's choice, the same */

static int ts2_vr_stereo_now(void)
{
    return xbox_vr_enabled() && (ts2_vr_playing() || ts2_vr_cutscene_fp());
}

/* RECOMP_TS2_VR_RETICLE_TEST=1 (research): the VR rules for the game's aim
 * mode and its reticle without a headset (ts2_vr_aim_mode). */
static int ts2_vr_reticle_test(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("RECOMP_TS2_VR_RETICLE_TEST");
        on = v && *v ? atoi(v) : 0;
    }
    return on;
}

static int ts2_vr_hidden(uint32_t site)
{
    /* The game's own aim reticle too, never drawn: VR aims with the hand. */
    return ts2_vr_in(k_ts2_vr_hidden, site) || ts2_vr_in(k_ts2_vr_reticle, site);
}

/* ── TimeSplitters 2: where each piece of 2D goes in widescreen ── */

/*
 * TimeSplitters 2 has no 16:9 mode. Its 2D -- menus, HUD, text, backdrops --
 * is positioned on the CPU in 640x480 pixels, and in widescreen the renderer
 * squeezes it back to 4:3 so the 16:9 stretch leaves it in proportion. Which
 * pieces should instead span the picture (a backdrop, a fade) or sit at an
 * edge (a HUD corner) the renderer can only guess from the vertices, and the
 * guess changes as things animate: the menu header juddered between the two.
 *
 * The code that drew a piece says what it is, the same way every frame. All
 * of the game's 2D reaches the GPU through one call, reserve(primitive,
 * format, ?, count), which reserves vertices in the engine's batch for the
 * caller to fill; flush sends the batch to DrawVertices. So:
 *
 *   - the reservation is wrapped, and reads its caller from the guest stack
 *     (a lifted call pushes the real return address first);
 *   - the engine's shared drawing functions above it are wrapped too, so a
 *     piece drawn through one is credited to the UI code that called it --
 *     the *site* is the caller of the outermost wrapped function;
 *   - k_ts2_ui_places says where each known site goes; unknown ones
 *     are left to the renderer (AUTO), exactly as before;
 *   - a reservation whose placement differs from the batch's flushes the
 *     batch first; the renderer is given the batch's placement as soon as
 *     anything is queued (the engine draws the batch by more than one way),
 *     and flush resets it once the batch is drawn, so a draw that
 *     never went through the batch (the glow passes, a movie) does not
 *     inherit a menu's placement.
 *
 * All wrapping, not replacing (manual_scan.py: extern ..._gen), so the lifted
 * bodies still do the work. Without widescreen nothing here changes a draw.
 *
 *   RECOMP_TS2_UI_SITES=1       flush at every site change and tag each batch
 *                               with its site, and print each site's chain
 *                               the first time it draws; with the renderer's
 *                               RECOMP_D3D8_2D_TAGS=1 that gives each site's
 *                               extent. How the table is built.
 *   RECOMP_TS2_UI_PLACE=<list>  site=placement pairs, comma separated, over
 *                               the table: 0008A0C1=stretch,000AB123=left
 *   RECOMP_TS2_UI_DEFAULT=<p>   placement for sites not in the table (auto)
 */

enum { TS2_UI_AUTO = 0, TS2_UI_STRETCH, TS2_UI_CENTRE, TS2_UI_LEFT, TS2_UI_RIGHT,
       TS2_UI_SIDE, TS2_UI_EDGE,
       TS2_UI_HIDDEN,                       /* XBOX_D3D8_2D_HIDDEN: not drawn (VR) */
       TS2_UI_GLOW,                         /* XBOX_D3D8_2D_GLOW: a light's glow (VR) */
       TS2_UI_GUN_LEFT, TS2_UI_GUN_RIGHT,   /* XBOX_D3D8_2D_GUN_*: HUD 2D on that gun (VR) */
       TS2_UI_WRIST_A, TS2_UI_WRIST_B };    /* XBOX_D3D8_2D_WRIST_*: HUD 2D on the wrist (VR) */

/* xboxrecomp src/hle/hle_d3d8_record.h: xbox_D3D8SetTwoDPlacement, recorded in
 * frame captures so a capture replays with these placements. Same values
 * as XBOX_D3D8_2D_*. */
extern void host_SetTwoDPlacement(int placement, uint32_t tag);
extern int  recomp_config_bool(const char *env_name, const char *key, int fallback);

typedef struct Ts2UiPlace { uint32_t site; int placement; } Ts2UiPlace;

/* Where the game draws what: each release's own table, in its
 * config/<region>/overrides.inc. Sites are return addresses in the game's
 * UI code, so they differ between releases. Ends at site 0.
 *
 * Built from the front end, screen by screen: frames captured with
 * RECOMP_TS2_UI_SITES=1, each site drawn alone and each left out with
 * d3d8_replay --each-tag / --each-tag-hidden, and the table tried on the
 * captures with --place before it went in. The rule: whatever covers
 * the screen spans the picture, the side decorations and the header's
 * left and right ends go to the edges of it, and everything a player
 * reads stays in proportion in the middle. A full-screen pass left to the
 * renderer's width guess was sometimes kept at 4:3, and its edge showed
 * as a seam down both old borders on every screen. */
extern const Ts2UiPlace k_ts2_ui_places[];
extern const uint32_t k_ts2_vr_menu[];      /* the menu pointer's sites (below) */

static Ts2UiPlace g_ts2_ui_extra[64];   /* RECOMP_TS2_UI_PLACE */
static int        g_ts2_ui_extra_count;
static int        g_ts2_ui_default = TS2_UI_AUTO;
static int        g_ts2_ui_mode = -1;   /* 0 off, 1 placing, 2 placing and tagging sites */

/* The batch: what is queued in it came from this site, with this placement. */
static int      g_ts2_batch_place = TS2_UI_AUTO;
static uint32_t g_ts2_batch_site;

/* Set while the HUD's ammo counter for one hand is drawn onto that gun in
 * VR (ts2_vr_hud_ammo): every piece it draws takes this placement. */
static int      g_ts2_gun_hud;

/* Set while a prop's screen paints its picture into the screen's corner to
 * copy it out (ts2_vr_screen_to_texture): every piece keeps its own pixels. */
static int      g_ts2_ui_corner;

/* Set while the Homing Launcher's lock-on markers for one target are drawn
 * in VR (ts2_vr_lock_marks): drawn as a light's glow is, at the target. */
static int      g_ts2_lock_mark;
static void     ts2_vr_lock_mark_drawn(void);
static float    g_ts2_lock_opacity = 100.0f;    /* LOCK-ON OPACITY, percent (below) */

/* The placement the renderer has now, so it is only told of changes (each
 * one is a chunk in a frame capture). */
static int      g_ts2_host_place = -1;
static uint32_t g_ts2_host_tag;
/* Set while a reservation flushes ahead of itself: the flush must not reset
 * the renderer's placement then (ts2_ui_reserve). */
static int      g_ts2_keep_host;

static void ts2_ui_host_place(int place, uint32_t tag)
{
    if (place == g_ts2_host_place && tag == g_ts2_host_tag)
        return;
    g_ts2_host_place = place;
    g_ts2_host_tag = tag;
    host_SetTwoDPlacement(place, tag);
}

/* The callers of the wrapped drawing functions now running, outermost first. */
static RECOMP_MANUAL_TLS uint32_t g_ts2_chain[8];
static RECOMP_MANUAL_TLS int      g_ts2_depth;

#define TS2_MEM32(a) (*(volatile uint32_t *)((uintptr_t)(uint32_t)(a) + g_xbox_mem_offset))

static int ts2_ui_parse_place(const char *s)
{
    if (!strncmp(s, "stretch", 7)) return TS2_UI_STRETCH;
    if (!strncmp(s, "centre", 6) || !strncmp(s, "center", 6)) return TS2_UI_CENTRE;
    if (!strncmp(s, "left", 4)) return TS2_UI_LEFT;
    if (!strncmp(s, "right", 5)) return TS2_UI_RIGHT;
    if (!strncmp(s, "side", 4)) return TS2_UI_SIDE;
    return TS2_UI_AUTO;
}

static int ts2_ui_table_size(void)
{
    int n = 0;

    while (k_ts2_ui_places[n].site)
        n++;
    return n;
}

static int ts2_ui_mode(void)
{
    const char *v;

    if (g_ts2_ui_mode >= 0)
        return g_ts2_ui_mode;
    g_ts2_ui_mode = recomp_config_bool("RECOMP_WIDESCREEN", "widescreen", 0) ? 1 : 0;
    /* In VR the placements say which 2D is the HUD (its own panel). */
    if (xbox_vr_enabled() || ts2_vr_scene_test())
        g_ts2_ui_mode = 1;
    v = getenv("RECOMP_TS2_UI_SITES");
    if (v && *v && strcmp(v, "0") != 0)
        g_ts2_ui_mode = 2;
    v = getenv("RECOMP_TS2_UI_DEFAULT");
    if (v && *v)
        g_ts2_ui_default = ts2_ui_parse_place(v);
    v = getenv("RECOMP_TS2_UI_PLACE");
    while (v && *v && g_ts2_ui_extra_count < (int)(sizeof g_ts2_ui_extra / sizeof g_ts2_ui_extra[0])) {
        char *end = NULL;
        unsigned long site = strtoul(v, &end, 16);

        if (!end || *end != '=')
            break;
        g_ts2_ui_extra[g_ts2_ui_extra_count].site = (uint32_t)site;
        g_ts2_ui_extra[g_ts2_ui_extra_count].placement = ts2_ui_parse_place(end + 1);
        g_ts2_ui_extra_count++;
        v = strchr(end, ',');
        if (v)
            v++;
    }
    if (k_ts2_vr_menu[0])
        xbox_vr_set_menu_tags(k_ts2_vr_menu[0], k_ts2_vr_menu[1]);
    if (g_ts2_ui_mode)
        fprintf(stderr, "[TS2-UI] 2D placement by call site: %d table entries, %d from "
                "RECOMP_TS2_UI_PLACE%s\n",
                ts2_ui_table_size(),
                g_ts2_ui_extra_count, g_ts2_ui_mode == 2 ? "; tagging sites" : "");
    return g_ts2_ui_mode;
}

static int ts2_vr_hidden(uint32_t site);
static void ts2_vr_glow_drawn(uint32_t site);
static int ts2_vr_in(const uint32_t *list, uint32_t site);

/* The front end's highlight bar and its items' text, for the menu pointer
 * (xbox_vr_set_menu_tags): each release's, in overrides.inc. In VR they
 * are drawn as batches of their own, tagged with their site, so the
 * renderer can measure them. */
extern const uint32_t k_ts2_vr_menu[];

static int ts2_ui_menu_site(uint32_t site)
{
    return site && xbox_vr_enabled() && ts2_vr_in(k_ts2_vr_menu, site);
}

/* The tag a batch is drawn under: its site while tagging, or in VR for
 * the menu pointer's sites; otherwise none. */
static uint32_t ts2_ui_tag(uint32_t site)
{
    return g_ts2_ui_mode == 2 || ts2_ui_menu_site(site) ? site : 0;
}

static int ts2_ui_place_for(uint32_t site)
{
    int i;

    if (g_ts2_gun_hud)
        return g_ts2_gun_hud;
    if (g_ts2_ui_corner)
        return TS2_UI_STRETCH;              /* a prop's screen, painted in the corner it copies */
    if (g_ts2_lock_mark)
        return TS2_UI_GLOW;                 /* a lock-on marker, at its target in the world */
    if ((xbox_vr_enabled() && ts2_vr_hidden(site)) ||
        (ts2_vr_reticle_test() && ts2_vr_in(k_ts2_vr_reticle, site)))
        return TS2_UI_HIDDEN;               /* the research switch: the reticle alone */
    if (g_ts2_vr_scene && ts2_vr_in(k_ts2_scene.letterbox, site))
        return TS2_UI_HIDDEN;               /* a scene kept first person: no letterbox */
    if (k_ts2_vr_lights[1] && site == k_ts2_vr_lights[1] && ts2_vr_own())
        return TS2_UI_HIDDEN;               /* the light test's points (VR's own lights) */
    {
        static int probe = -1;              /* RECOMP_VR_GLOW_PROBE: a glow's draw seen without a headset */
        if (probe < 0)
            probe = getenv("RECOMP_VR_GLOW_PROBE") != NULL;
        if ((xbox_vr_enabled() || probe) && ts2_vr_in(k_ts2_vr_glow, site))
            return TS2_UI_GLOW;
    }
    /* HUD that spans the picture (the health and armour arcs framing the
     * view): on the HUD panel in VR, not painted flat into each eye. */
    if (xbox_vr_enabled() && ts2_vr_in(k_ts2_vr_hud, site))
        return TS2_UI_CENTRE;
    for (i = 0; i < g_ts2_ui_extra_count; i++)
        if (g_ts2_ui_extra[i].site == site)
            return g_ts2_ui_extra[i].placement;
    for (i = 0; k_ts2_ui_places[i].site; i++)
        if (k_ts2_ui_places[i].site == site)
            return k_ts2_ui_places[i].placement;
    return g_ts2_ui_default;
}

/* Tagging mode: say once which chain a new site came through. */
static void ts2_ui_note_site(uint32_t site, uint32_t leaf)
{
    static uint32_t seen[512];
    static int seen_count;
    int i;

    for (i = 0; i < seen_count; i++)
        if (seen[i] == site)
            return;
    if (seen_count < (int)(sizeof seen / sizeof seen[0]))
        seen[seen_count++] = site;
    RECOMP_DIAG_LOCK();
    fprintf(stderr, "[TS2-UI] site %08X:", site);
    for (i = 0; i < g_ts2_depth && i < 8; i++)
        fprintf(stderr, " %08X ->", g_ts2_chain[i]);
    fprintf(stderr, " %08X -> reserve\n", leaf);
    RECOMP_DIAG_UNLOCK();
    fflush(stderr);
}

/* Run the batch flush from here. A lifted function returns with `ret`, so
 * it needs a return address on the guest stack to pop. */
static void ts2_ui_flush(void (*flush)(void))
{
    g_esp -= 4;
    TS2_MEM32(g_esp) = 0;
    flush();
}

static void ts2_ui_reserve(void (*reserve)(void), void (*flush)(void))
{
    if (ts2_ui_mode()) {
        uint32_t leaf = TS2_MEM32(g_esp);
        uint32_t site = g_ts2_depth ? g_ts2_chain[0] : leaf;
        int place = ts2_ui_place_for(site);

        if (xbox_vr_enabled() && ts2_vr_in(k_ts2_vr_seccam, site))
            g_ts2_frame_seccam = 1;

        int change = place != g_ts2_batch_place || place == TS2_UI_SIDE || place == TS2_UI_GLOW ||
                     place == TS2_UI_GUN_LEFT || place == TS2_UI_GUN_RIGHT ||
                     ((g_ts2_ui_mode == 2 || ts2_ui_menu_site(site) ||
                       ts2_ui_menu_site(g_ts2_batch_site)) && site != g_ts2_batch_site);

        if (g_ts2_ui_mode == 2)
            ts2_ui_note_site(site, leaf);
        if (change) {
            /* The queue holds another site's pieces: draw them under their
             * own placement before this one's join it. A SIDE site's pieces
             * are drawn one by one, since the renderer pins each draw to the
             * edge it is nearer and one draw holding both hands' ammo would
             * be pinned to neither. A GLOW site's too: the renderer
             * takes each draw's middle as its one glow's. The renderer keeps the old placement
             * through the reservation below (see there). */
            g_ts2_keep_host = 1;
            ts2_ui_flush(flush);
            g_ts2_keep_host = 0;
        }
        /* The engine keeps more than one batch (by format, it seems), and
         * flush does not always draw the one that holds the last pieces:
         * the reservation itself draws it, when the next piece does not fit
         * it, by its own way (a function under reserve calls the draw). So the
         * renderer holds the old batch's placement until that has happened,
         * and takes the new one after, for the pieces now queued -- whose
         * batch may be drawn by either way. Setting the new one first put
         * the right hand's ammo bars, the last piece before the next site,
         * under that site's placement and left them in the 4:3 layout. */
        /* A glow's depth, set once the glow before it has been drawn
         * (the flush above), for this one (ts2_vr_glow_drawn). */
        if (xbox_vr_enabled() && place == TS2_UI_GLOW) {
            if (g_ts2_lock_mark)
                ts2_vr_lock_mark_drawn();
            else
                ts2_vr_glow_drawn(site);
        }
        reserve();
        if (change) {
            g_ts2_batch_place = place;
            g_ts2_batch_site = site;
        }
        ts2_ui_host_place(g_ts2_batch_place, ts2_ui_tag(g_ts2_batch_site));
        return;
    }
    reserve();
}

static void ts2_ui_batch_flush(void (*flush)(void))
{
    if (g_ts2_ui_mode <= 0) {
        flush();
        return;
    }
    ts2_ui_host_place(g_ts2_batch_place, ts2_ui_tag(g_ts2_batch_site));
    flush();
    /* The batch is empty again: a draw that never went through it (a glow
     * pass, a movie) must not inherit its placement -- unless a reservation
     * is flushing ahead of itself, when another batch may still be drawn
     * under this placement (ts2_ui_reserve). */
    if (!g_ts2_keep_host)
        ts2_ui_host_place(TS2_UI_AUTO, 0);
}

/* The engine's shared drawing functions: the helpers that reserve vertices
 * for many callers (quads, sprites, text), and the ones above them that the
 * menu and HUD code call. Whoever called the outermost of them is the site.
 * Each release wraps its own: ts2_ui_enter(), the lifted body, ts2_ui_leave(). */
static void ts2_ui_enter(void)
{
    if (g_ts2_ui_mode > 0) {
        if (g_ts2_depth < 8)
            g_ts2_chain[g_ts2_depth] = TS2_MEM32(g_esp);
        g_ts2_depth++;
    }
}

static void ts2_ui_leave(void)
{
    if (g_ts2_ui_mode > 0 && g_ts2_depth > 0)
        g_ts2_depth--;
}

/* The pause menu's button prompts take their A, B, X and Y from the top row
 * of the buttons atlas (textures/misc/xbbuttons.xbt, 128x64: B, A, X, Y at
 * 32x32 each, START, BACK and two arrows below them), and those four are
 * stored upside down in the game's data: decoded, the A and the Y read
 * inverted and each shine is at the bottom, while START, BACK and the arrows
 * are the right way up. The game draws them as stored (rows 0 to 31, top to
 * bottom), so on the console too they show upside down. Button icons inside
 * text come from four other textures (xbstdbutton1-4), which are upright.
 * The one call that draws a face button from the atlas is given its rows
 * bottom to top instead, the way the game itself makes its down arrow out of
 * the up arrow. Each release names that call's return address
 * (k_ts2_pad_atlas_site, 0 where it has not been found). The sprite call's
 * arguments after the return address: x0, y0, x1, y1, then u0, v0, u1, v1 in
 * texels times 16, then the colour; the caller pops them, so they are
 * changed in place. */
extern const uint32_t k_ts2_pad_atlas_site;

static void ts2_pad_buttons_upright(void)
{
    if (k_ts2_pad_atlas_site && TS2_MEM32(g_esp) == k_ts2_pad_atlas_site &&
        TS2_MEM32(g_esp + 0x18) == 0 && TS2_MEM32(g_esp + 0x20) == 0x1F0) {
        TS2_MEM32(g_esp + 0x18) = 0x1F0;
        TS2_MEM32(g_esp + 0x20) = 0;
    }
}

/* ── TimeSplitters 2: extra playable characters, declared by mods ── */

/*
 * A mod adds a playable character by taking a roster slot and a chr id that
 * has files on the disc but nobody plays (docs/formats/roster.md, "Adding a
 * character (mods)"). It says so in <mod>/ts2/characters.ini, read once at
 * start-up from every folder in RECOMP_MODS that has one, in that order
 * (ts2_chars_resolve says who wins when two want the same thing). Its model
 * goes where that chr id's files are (ob/chrs/chrNN.xbr in chr.pak,
 * ob/chrincs/chrNN.xbr in chrinc.pak), its portrait into the front end's
 * pak, as loose files the game is served from the mod (ts2_paks_mount,
 * below); this is the part the game's tables need:
 *
 *   [Agent Static]
 *   slot = next               ; a spare slot (127-158 on PAL), or 0-126 to
 *                             ; take over the character there
 *   chr = 70                  ; chr id: its model, definition and files
 *   name = Agent Static       ; in every language; name.fr = ... and so on
 *   bio = Nobody knows ...    ; the Gallery's description; bio.fr = ... too
 *   portrait = textures/misc/chrimage_agentstatic.xbt   ; a file in the paks
 *   background = neo          ; the set's chrblank_<set>, shown while locked
 *   unlock = start            ; start, never, or keep (the slot's own rule)
 *   stats = 61                ; optional: Stamina/Agility/Accuracy of this chr id
 *   sounds = 61               ; optional: this chr id's voice set
 *
 * Without such a file nothing below changes anything. All of it is data in
 * the game's own tables, written once before the game's main() runs:
 *
 *   - the roster entry (slot * 0x20): chr id, portrait, background, unlock
 *     kind (1 "always"); every screen that lists characters walks this table
 *     and asks the unlock rule, so the entry appears in Arcade's Select
 *     Character list, the bot list and the Gallery with no code change;
 *   - the name: the definition (chr * 0x44) names its character by a text
 *     id, and every place that shows a character's name (the select screen,
 *     the Gallery, the bot list, the scoreboard) looks that id up in the
 *     language's string table; that id's entry in each of the five tables
 *     is pointed at the new name, in guest memory; the Gallery's description
 *     is text bio_base + chr id, and is repointed the same way;
 *   - the portrait: the roster names it by an index into the texture list,
 *     whose entry holds a path ("host0:textures/misc/chrimage_ped3.raw" for
 *     the .xbt of that name in a pak). The entry's path is pointed at the new
 *     file's name, so the old portrait stays on the disc, untouched;
 *   - optionally the stats (+0x2C class, +0x30-0x38 per difficulty, +0x3C
 *     agility) and the sound set (+0x04) copied from another character.
 *
 * The roster is the disc's 127 entries and, on PAL, 32 spare slots after
 * them: config/pal/xbe_patches.json moves it into a section of its own and
 * repoints the code before the lift. A spare slot is the Consultant's entry
 * (the disc's one hidden character, slot 126) with a portrait of its own:
 * unlock kind 0, which hides it from every list, so without a mod nothing
 * changes. Two things the patches cannot do are done here:
 *
 *   - The Gallery draws the first n entries, n the number whose kind is not
 *     0, so a hidden slot among the shown ones (slot 126, below the spare
 *     slots) would take a shown one's cell. Once a mod's characters are in,
 *     the hidden entries are moved behind the shown ones (ts2_chars_compact);
 *     nothing keeps a roster index past a screen, only chr ids.
 *   - sub_0008FAE0, which draws a Select Character item's portrait, finds
 *     its character by chr id in the first 127 entries only (its count is
 *     an imm8 the patches cannot raise). ts2_chars_item_draw moves an entry
 *     past them into that range for the call.
 *
 * The Gallery (Options > Player Options > View Gallery) shows the roster as
 * one 14 x 9 grid, which 126 characters fill; a 127th would start a tenth
 * row below the panel. ts2_gallery_build widens it to as many columns as
 * nine rows need and ts2_gallery_draw draws its cells smaller to match.
 */
typedef struct Ts2Roster {
    uint32_t roster;          /* 0x20-byte entries: chr id, portrait, background, unlock[5] */
    int      roster_count;    /* with the spare slots */
    int      spare_first;     /* the first spare slot: the disc's count */
    int      search_count;    /* the entries sub_0008FAE0's chr id search covers */
    uint32_t defs;            /* 0x44-byte character definitions, by chr id */
    int      def_count;
    uint32_t textures;        /* 0x10-byte texture list entries, at their +8: the path;
                               * -8 how to load, -4 load flags, +4 the handle */
    int      texture_count;
    int      blank_first;     /* chrblank_<set> textures, in the texture list */
    int      blank_count;
    uint32_t strings;         /* one string table per language */
    int      languages;
    int      string_count;
    uint32_t gallery_columns; /* the Gallery grid's column and row counts */
    uint32_t gallery_rows;
    uint32_t gallery_scale;   /* the float the Gallery scales its cells by */
    int      bio_base;        /* text id of chr id 0's Gallery description */
} Ts2Roster;

/* Each release's, in its config/<region>/overrides.inc; roster 0 means not
 * found in that release yet. */
extern const Ts2Roster k_ts2_roster;

/* xboxrecomp src/kernel: kernel_path.c, xbox_memory_layout.c */
extern int         xbox_mods_count(void);
extern const char *xbox_mods_dir(int i);
extern uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment);

#define TS2_MEM16(a) (*(volatile int16_t *)((uintptr_t)(uint32_t)(a) + g_xbox_mem_offset))
#define TS2_PTR8(a)  ((char *)((uintptr_t)(uint32_t)(a) + g_xbox_mem_offset))

enum { TS2_CHR_MAX = 64, TS2_LANGS = 5, TS2_SLOT_NEXT = -2 };

typedef struct Ts2Char {
    char title[64];
    int  slot, chr, stats_from, sounds_from, unlock;  /* unlock: -1 keep, else kind */
    int  mod;                                         /* the RECOMP_MODS folder it came from */
    int  skip;                                        /* lost to another, or invalid */
    char name[TS2_LANGS][64];                         /* Latin-1; "" = name[0] */
    char bio[TS2_LANGS][400];
    char portrait[128];
    char background[32];
} Ts2Char;

static Ts2Char g_ts2_chars[TS2_CHR_MAX];
static int     g_ts2_char_count;
static int     g_ts2_gallery_cols;     /* 0: the game's own grid */
static int     g_ts2_gallery_base;     /* the game's own column count */

static char *ts2_trim(char *s)
{
    char *e;

    while (*s == ' ' || *s == '\t')
        s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        *--e = 0;
    return s;
}

/* The game's strings are Latin-1 (e.g. "Pr\xe4zision"); the file is UTF-8. */
static void ts2_to_latin1(char *out, size_t n, const char *in)
{
    size_t o = 0;
    const unsigned char *s = (const unsigned char *)in;

    while (*s && o + 1 < n) {
        unsigned c = *s++;
        if (c >= 0xC0 && c < 0xE0 && (*s & 0xC0) == 0x80) {
            c = ((c & 0x1F) << 6) | (*s++ & 0x3F);
            if (c > 0xFF)
                c = '?';
        } else if (c >= 0x80) {
            while ((*s & 0xC0) == 0x80)
                s++;
            c = '?';
        }
        out[o++] = (char)c;
    }
    out[o] = 0;
}

static void ts2_chars_read(const char *path, int mod)
{
    static const char *const langs[TS2_LANGS] = { "en", "fr", "de", "it", "es" };
    FILE *f = fopen(path, "r");
    char line[512];
    Ts2Char *c = NULL;

    if (!f) {
        fprintf(stderr, "[TS2-CHR] cannot read %s\n", path);
        return;
    }
    while (fgets(line, sizeof line, f)) {
        char *s = ts2_trim(line), *eq, *key, *val, *semi;

        if (!*s || *s == ';' || *s == '#')
            continue;
        if (*s == '[') {
            if (g_ts2_char_count == TS2_CHR_MAX) {
                fprintf(stderr, "[TS2-CHR] more than %d characters; the rest are ignored\n",
                        TS2_CHR_MAX);
                c = NULL;
                continue;
            }
            c = &g_ts2_chars[g_ts2_char_count++];
            memset(c, 0, sizeof *c);
            c->slot = c->chr = c->stats_from = c->sounds_from = -1;
            c->unlock = 1;
            c->mod = mod;
            snprintf(c->title, sizeof c->title, "%s", ts2_trim(s + 1));
            if (strchr(c->title, ']'))
                *strchr(c->title, ']') = 0;
            continue;
        }
        eq = strchr(s, '=');
        if (!c || !eq)
            continue;
        *eq = 0;
        key = ts2_trim(s);
        val = eq + 1;
        semi = strchr(val, ';');       /* a comment after the value */
        if (semi)
            *semi = 0;
        val = ts2_trim(val);
        if (!strcmp(key, "slot"))            c->slot = !strcmp(val, "next") ? TS2_SLOT_NEXT : atoi(val);
        else if (!strcmp(key, "chr"))        c->chr = atoi(val);
        else if (!strcmp(key, "stats"))      c->stats_from = atoi(val);
        else if (!strcmp(key, "sounds"))     c->sounds_from = atoi(val);
        else if (!strcmp(key, "portrait"))   snprintf(c->portrait, sizeof c->portrait, "%s", val);
        else if (!strcmp(key, "background")) snprintf(c->background, sizeof c->background, "%s", val);
        else if (!strcmp(key, "unlock"))
            c->unlock = !strcmp(val, "never") ? 0 : !strcmp(val, "keep") ? -1 : 1;
        else if (!strncmp(key, "name", 4) || !strncmp(key, "bio", 3)) {
            int bio = key[0] == 'b', n = bio ? 3 : 4, l;
            for (l = 0; l < TS2_LANGS; l++)
                if (key[n] == 0 ? l == 0 : (key[n] == '.' && !strcmp(key + n + 1, langs[l])))
                    break;
            if (l < TS2_LANGS && bio)
                ts2_to_latin1(c->bio[l], sizeof c->bio[l] - 1, val);
            else if (l < TS2_LANGS)
                ts2_to_latin1(c->name[l], sizeof c->name[l], val);
        }
    }
    fclose(f);
}

/* A copy of s in guest memory, which the game keeps a pointer to. */
static uint32_t ts2_guest_string(const char *s)
{
    uint32_t va = xbox_HeapAlloc((uint32_t)strlen(s) + 1, 4);

    if (va)
        memcpy(TS2_PTR8(va), s, strlen(s) + 1);
    return va;
}

/* Text id `text` in every language's table, pointed at a copy of the
 * language's own string, else the first one's. */
static void ts2_set_text(const Ts2Roster *r, int text, char (*str)[400], char (*name)[64])
{
    int l;

    if (text <= 0 || text >= r->string_count)
        return;
    for (l = 0; l < r->languages && l < TS2_LANGS; l++) {
        const char *v = str ? (str[l][0] ? str[l] : str[0]) : (name[l][0] ? name[l] : name[0]);
        uint32_t table = TS2_MEM32(r->strings + 4u * (uint32_t)l);
        uint32_t s = ts2_guest_string(v);
        if (table && s)
            TS2_MEM32(table + 4u * (uint32_t)text) = s;
    }
}

static void ts2_char_apply(const Ts2Roster *r, const Ts2Char *c)
{
    uint32_t entry = r->roster + (uint32_t)c->slot * 0x20;
    uint32_t def = r->defs + (uint32_t)c->chr * 0x44;
    int text = TS2_MEM16(def);

    TS2_MEM32(entry) = (uint32_t)c->chr;
    if (c->unlock >= 0)
        TS2_MEM32(entry + 0x0C) = (uint32_t)c->unlock;

    /* The name, by its text id. Another definition naming the same id would
     * be renamed too; none of the unplayed ids shares one (roster.md). */
    if (c->name[0][0])
        ts2_set_text(r, text, NULL, (char (*)[64])c->name);
    /* The Gallery's description ends in a line break, as the game's do. */
    if (c->bio[0][0] && r->bio_base) {
        Ts2Char tmp = *c;
        int l;
        for (l = 0; l < TS2_LANGS; l++)
            if (tmp.bio[l][0] && tmp.bio[l][strlen(tmp.bio[l]) - 1] != '\n')
                strcat(tmp.bio[l], "\n");
        ts2_set_text(r, r->bio_base + c->chr, tmp.bio, NULL);
    }

    /* The portrait: the slot's texture list entry now names the mod's file.
     * The list's paths are "host0:<path in the pak, ending .raw>" and the
     * game finds the .xbt of that name. */
    if (c->portrait[0]) {
        int tex = (int)TS2_MEM32(entry + 4);
        char path[160];
        char *dot;

        snprintf(path, sizeof path, "host0:%s", c->portrait);
        dot = strrchr(path, '.');
        if (dot && strchr(dot, '/') == NULL)
            strcpy(dot, ".raw");
        else
            strncat(path, ".raw", sizeof path - strlen(path) - 1);
        if (tex >= 0 && tex < r->texture_count) {
            uint32_t t = r->textures + (uint32_t)tex * 0x10;
            /* A spare slot's entry has load flags 0, so no level loads it;
             * it takes how and when slot 0's portrait is loaded (the front
             * end's chrimage_* textures, flags 3). */
            if (TS2_MEM32(t - 4) == 0) {
                uint32_t like = r->textures + TS2_MEM32(r->roster + 4) * 0x10;
                TS2_MEM32(t - 8) = TS2_MEM32(like - 8);
                TS2_MEM32(t - 4) = TS2_MEM32(like - 4);
            }
            TS2_MEM32(t) = ts2_guest_string(path);
        }
    }

    /* The set background shown while locked: chrblank_<set>.raw. */
    if (c->background[0]) {
        char want[48];
        int t;

        snprintf(want, sizeof want, "chrblank_%s.raw", c->background);
        for (t = r->blank_first; t < r->blank_first + r->blank_count; t++) {
            const char *p = TS2_PTR8(TS2_MEM32(r->textures + (uint32_t)t * 0x10));
            const char *slash = strrchr(p, '/');
            if (slash && !strcmp(slash + 1, want)) {
                TS2_MEM32(entry + 8) = (uint32_t)t;
                break;
            }
        }
    }

    if (c->stats_from >= 0 && c->stats_from < r->def_count) {
        uint32_t from = r->defs + (uint32_t)c->stats_from * 0x44;
        uint32_t o;
        for (o = 0x2C; o <= 0x3C; o += 4)
            TS2_MEM32(def + o) = TS2_MEM32(from + o);
    }
    if (c->sounds_from >= 0 && c->sounds_from < r->def_count)
        TS2_MEM32(def + 4) = TS2_MEM32(r->defs + (uint32_t)c->sounds_from * 0x44 + 4);

    fprintf(stderr, "[TS2-CHR] %s: roster slot %d = chr id %d (chr%02d.xbr), name text %d "
            "\"%s\", portrait %d \"%s\", background %u, unlock kind %u\n",
            c->title, c->slot, c->chr, c->chr + 1, text, c->name[0],
            (int)TS2_MEM32(entry + 4), c->portrait[0] ? c->portrait : "(the slot's own)",
            (unsigned)TS2_MEM32(entry + 8), (unsigned)TS2_MEM32(entry + 0x0C));
}

/* Every mod's sections, merged. A section is skipped, with a line saying
 * why, when its chr id or slot is out of range, when an earlier section
 * (an earlier mod in RECOMP_MODS, or earlier in the same file) already has
 * its chr id, or when its numbered slot is already an earlier section's.
 * Then `slot = next` sections, in the same order, take the free spare slots
 * no remaining section names, until the 32 run out. Numbered slots are
 * placed first so a later mod's `slot = 130` does not lose to an earlier
 * mod's `next`, which can take another spare slot instead. */
static void ts2_chars_resolve(const Ts2Roster *r)
{
    int i, j, slot;

    for (i = 0; i < g_ts2_char_count; i++) {
        Ts2Char *c = &g_ts2_chars[i];
        if (c->chr < 0 || c->chr >= r->def_count ||
            (c->slot != TS2_SLOT_NEXT && (c->slot < 0 || c->slot >= r->roster_count))) {
            fprintf(stderr, "[TS2-CHR] %s (mod %d): needs slot 0-%d or next (a free spare "
                    "slot, %d-%d) and chr 0-%d; skipped\n", c->title, c->mod,
                    r->roster_count - 1, r->spare_first, r->roster_count - 1, r->def_count - 1);
            c->skip = 1;
            continue;
        }
        for (j = 0; j < i && !c->skip; j++) {
            const Ts2Char *o = &g_ts2_chars[j];
            if (o->skip)
                continue;
            if (o->chr == c->chr) {
                fprintf(stderr, "[TS2-CHR] %s (mod %d, %s): chr id %d is already [%s]'s "
                        "(mod %d, %s); skipped. One of the two needs another chr id.\n",
                        c->title, c->mod, xbox_mods_dir(c->mod), c->chr, o->title, o->mod,
                        xbox_mods_dir(o->mod));
                c->skip = 1;
            } else if (c->slot != TS2_SLOT_NEXT && o->slot == c->slot) {
                fprintf(stderr, "[TS2-CHR] %s (mod %d, %s): roster slot %d is already [%s]'s "
                        "(mod %d, %s); skipped. slot = next takes a free one.\n", c->title,
                        c->mod, xbox_mods_dir(c->mod), c->slot, o->title, o->mod,
                        xbox_mods_dir(o->mod));
                c->skip = 1;
            }
        }
    }
    for (i = 0; i < g_ts2_char_count; i++) {
        Ts2Char *c = &g_ts2_chars[i];
        if (c->skip || c->slot != TS2_SLOT_NEXT)
            continue;
        for (slot = r->spare_first; slot < r->roster_count; slot++) {
            int taken = 0;
            for (j = 0; j < g_ts2_char_count && !taken; j++)
                taken = j != i && !g_ts2_chars[j].skip && g_ts2_chars[j].slot == slot;
            if (!taken)
                break;
        }
        if (slot < r->roster_count) {
            c->slot = slot;
        } else {
            fprintf(stderr, "[TS2-CHR] %s (mod %d, %s): every spare slot (%d-%d) is taken; "
                    "skipped\n", c->title, c->mod, xbox_mods_dir(c->mod), r->spare_first,
                    r->roster_count - 1);
            c->skip = 1;
        }
    }
}

/* The shown entries (unlock kind not 0) first, in their order, then the
 * hidden ones: the Gallery draws the first n entries, n the shown count, so
 * a hidden slot among them (126, the Consultant, before the spare slots)
 * would take a cell from the last shown one. The lists of characters walk
 * the table in order and skip hidden entries, so their order is unchanged;
 * what the game keeps of a character beyond a screen (profile, bot sets,
 * players) is its chr id, not its slot. */
static void ts2_chars_compact(const Ts2Roster *r)
{
    static uint32_t hidden[256 * 8];
    int i, k, shown = 0, n = 0;

    if (r->roster_count > 256)
        return;
    for (i = 0; i < r->roster_count; i++) {
        uint32_t e = r->roster + (uint32_t)i * 0x20;
        if (TS2_MEM32(e + 0x0C)) {
            if (shown != i)
                for (k = 0; k < 8; k++)
                    TS2_MEM32(r->roster + (uint32_t)shown * 0x20 + 4u * k) = TS2_MEM32(e + 4u * k);
            shown++;
        } else {
            for (k = 0; k < 8; k++)
                hidden[n * 8 + k] = TS2_MEM32(e + 4u * k);
            n++;
        }
    }
    for (i = 0; i < n; i++)
        for (k = 0; k < 8; k++)
            TS2_MEM32(r->roster + (uint32_t)(shown + i) * 0x20 + 4u * k) = hidden[i * 8 + k];
    fprintf(stderr, "[TS2-CHR] roster: %d shown, then %d hidden (%d slots)\n",
            shown, n, r->roster_count);
}

static void ts2_paks_init(void);

/* The game's main(argc, argv): the mods are indexed and the tables patched
 * before it reads them. */
static void ts2_chars_main(void (*main_fn)(void))
{
    const Ts2Roster *r = &k_ts2_roster;
    int i, m, files = 0, applied = 0;

    ts2_paks_init();
    for (m = 0; m < xbox_mods_count(); m++) {
        char path[1024];
        FILE *f;
        snprintf(path, sizeof path, "%s/ts2/characters.ini", xbox_mods_dir(m));
        f = fopen(path, "r");
        if (!f)
            continue;
        fclose(f);
        files++;
        if (!r->roster) {
            fprintf(stderr, "[TS2-CHR] %s: the roster has not been found in this "
                    "release; no characters added\n", path);
            continue;
        }
        fprintf(stderr, "[TS2-CHR] characters from %s (mod %d)\n", path, m);
        ts2_chars_read(path, m);
    }
    if (g_ts2_char_count) {
        ts2_chars_resolve(r);
        for (i = 0; i < g_ts2_char_count; i++) {
            if (g_ts2_chars[i].skip)
                continue;
            ts2_char_apply(r, &g_ts2_chars[i]);
            applied++;
        }
        if (applied)
            ts2_chars_compact(r);
        fprintf(stderr, "[TS2-CHR] %d of %d characters, from %d mods, added\n", applied,
                g_ts2_char_count, files);
    }
    fflush(stderr);
    main_fn();
}

/* sub_0008FAE0(list, item, rect) draws one item of the Select Character
 * list: it looks the item's chr id (+0x18) up in the roster for the
 * portrait, among the first 127 entries only (the bound is an imm8, which
 * the XBE patches cannot raise; config/pal/xbe_patches.json). For an item
 * whose character is further on, its entry and the last one in reach trade
 * places for the call. The draw reads that one entry, by chr id, and keeps
 * nothing. Without a mod's characters this only calls the game. */
static void ts2_chars_item_draw(void (*draw)(void))
{
    const Ts2Roster *r = &k_ts2_roster;
    uint32_t item, chr, a, b, t;
    int i, k = -1;

    if (!g_ts2_char_count || !r->roster || r->search_count >= r->roster_count) {
        draw();
        return;
    }
    item = TS2_MEM32(g_esp + 8);            /* [esp] is the return address */
    chr = item ? TS2_MEM32(item + 0x18) : 0xFFFFFFFFu;
    for (i = 0; i < r->roster_count && k < 0; i++)
        if (TS2_MEM32(r->roster + (uint32_t)i * 0x20) == chr)
            k = i;
    if (k < r->search_count) {
        draw();
        return;
    }
    a = r->roster + (uint32_t)k * 0x20;
    b = r->roster + (uint32_t)(r->search_count - 1) * 0x20;
    for (i = 0; i < 0x20; i += 4) {
        t = TS2_MEM32(a + i); TS2_MEM32(a + i) = TS2_MEM32(b + i); TS2_MEM32(b + i) = t;
    }
    draw();
    for (i = 0; i < 0x20; i += 4) {
        t = TS2_MEM32(a + i); TS2_MEM32(a + i) = TS2_MEM32(b + i); TS2_MEM32(b + i) = t;
    }
}

/* The Gallery's grid: the build sets 14 columns and 9 rows after the fact.
 * With more shown entries (unlock kind not 0) than cells, it gets as many
 * columns as 9 rows need; the cursor code already copes with a part-filled
 * last row (it wraps by rows * columns - count). */
static void ts2_gallery_build(void (*build)(void))
{
    const Ts2Roster *r = &k_ts2_roster;
    uint32_t cols, rows;
    int i, shown = 0;

    build();
    if (!g_ts2_char_count || !r->roster)
        return;
    for (i = 0; i < r->roster_count; i++)
        if (TS2_MEM32(r->roster + (uint32_t)i * 0x20 + 0x0C))
            shown++;
    cols = TS2_MEM32(r->gallery_columns);
    rows = TS2_MEM32(r->gallery_rows);
    if (cols && rows && (uint32_t)shown > cols * rows) {
        g_ts2_gallery_base = (int)cols;
        g_ts2_gallery_cols = (int)((shown + rows - 1) / rows);
        TS2_MEM32(r->gallery_columns) = (uint32_t)g_ts2_gallery_cols;
    }
}

/* The cells are a fixed fraction (a float in .rdata, 0.45 of a portrait's
 * size) of the portrait apart, so a fifteenth column runs past the panel's
 * right edge. For the draw alone, that fraction is made 14/15 of itself
 * (the game's columns over the new count):
 * the grid keeps its width and every cell its place in it. Other code reads
 * the same float, hence put back straight after. */
static void ts2_gallery_draw(void (*draw)(void))
{
    const Ts2Roster *r = &k_ts2_roster;
    float scale;

    if (!g_ts2_gallery_cols || !r->gallery_scale ||
        TS2_MEM32(r->gallery_columns) != (uint32_t)g_ts2_gallery_cols) {
        draw();
        return;
    }
    scale = TS2_MEMF(r->gallery_scale);
    TS2_MEMF(r->gallery_scale) = scale * (float)g_ts2_gallery_base / (float)g_ts2_gallery_cols;
    draw();
    TS2_MEMF(r->gallery_scale) = scale;
}

/* ── TimeSplitters 2: loose mod files inside the paks ────────── */

/*
 * Every file the game reads (models, textures, sounds, levels) is inside a
 * .pak on the disc, and a level does not share them: each story and arcade
 * level pak carries its own copy of every character in it. The toolkit's
 * RECOMP_MODS replaces whole files, so a mod used to be a set of rebuilt
 * paks, and two mods that both touched chr.pak could not both apply. Here a
 * mod folder may also hold single files from inside paks, laid out as the
 * tools/ts2mod.py source is:
 *
 *   files/<path in a pak>                that file, in whichever pak holds it
 *   paks/<pak under data>/<path in a pak>  that file in that pak only
 *                                         (paks/chr.pak/ob/chrs/chr71.xbr)
 *
 * and every RECOMP_MODS folder's are served at once. For one name in one
 * pak the first mod in RECOMP_MODS that supplies it wins, a mod's paks/<pak>
 * before its files/, then the pak's own copy (which may itself be a whole
 * pak from a mod: the loose files stack on top of it).
 *
 * How the game finds a file (code, PAL): sub_00085DB0 mounts a pak -- opens
 * it, reads its directory into memory and fills one 32-byte record of the
 * table at 0x358A38 (count at 0x358A18): +0 the open file, +0xC the entry
 * count, +0x10 the whole pak's address when it is read into memory (the
 * animation paks), +0x14 a P4CK directory (60-byte entries: name[48],
 * position, length, packed length) or +0x18 a P8CK one (12-byte entries:
 * name pointer, length, position, sorted by name: it is binary searched),
 * +0x1C the pak's path. sub_00086300 and sub_000860A0 look a name up in
 * every mounted P4CK and P8CK directory and return the entry, leaving the
 * record that held it in 0x358A30. Everything that reads a file takes its
 * length and position from that entry, through four functions only:
 * sub_00086430 (the length, for the buffer), sub_000863C0 (the address in
 * memory, for a pak read into memory), sub_000864B0 (seek and read) and
 * sub_00086880 (an overlapped read, for the character-select previews and
 * streamed loads). Nothing else touches the table.
 *
 * So a mod's file goes into the directory itself, as the pak is mounted
 * (ts2_paks_mount): a pak's entry for it gets the mod file's length (so the
 * size the game allocates is right everywhere) and a position that is no
 * offset in the pak; a name the pak lacks gets a new entry (a copy of the
 * directory with it inserted in order). A pak read into memory gets a
 * position that points at a copy of the file in guest memory, so
 * sub_000863C0 hands that out with no hook. The two read functions are
 * wrapped (ts2_paks_read, ts2_paks_read_async): they ask the game's own
 * lookups which entry the name resolves to, and serve the mod's file when it
 * is one of these.
 *
 * Where files/ applies. Texture numbers are global, but textures/0478.xbt
 * is another picture in story/l_20_ST.pak and arcade/l_43_AR.pak than in
 * chr.pak (the only clash among the disc's textures and models: every other
 * name has one content across all 68 paks). A files/ entry therefore
 * replaces a pak's copy only when that copy is as long as chr.pak's (read
 * from chr.pak's directory once at start-up); a name chr.pak lacks is
 * replaced everywhere. For a clashing name, use paks/<pak>/. A files/ name
 * a pak lacks is added to every P8CK pak not read into memory (level paks,
 * chr, gun, sounds), so the game finds it whichever level is loaded; P4CK
 * paks are searched before P8CK ones whatever their mount order, so a copy
 * added to them would hide a level's own. paks/<pak>/ adds to that pak
 * whatever its kind.
 *
 * The mods are indexed once, at start-up (xboxrecomp xbox_mods_walk); a
 * mount only compares the pak's directory against that index, and a read
 * opens the one host file it needs.
 */
typedef struct Ts2Paks {
    uint32_t table;          /* the mounted paks: 32-byte records (above) */
    uint32_t count;          /* dword: records in use */
    int      max;            /* records the table holds */
    uint32_t current;        /* dword: the record of the last lookup's file */
    uint32_t read_pending;   /* dword: sub_00086880 issued a read the game still polls */
    void   (*find_p4)(void); /* (name): its P4CK entry in any mounted pak, or 0 */
    void   (*find_p8)(void); /* (name): its P8CK entry, or 0 */
} Ts2Paks;

/* Each release's, in its config/<region>/overrides.inc; table 0 means not
 * found in that release yet, and nothing here runs. */
extern const Ts2Paks k_ts2_paks;

/* xboxrecomp src/kernel/kernel.h */
typedef void (*xbox_mods_walk_fn)(const char *rel, const char *host_path,
                                  unsigned long long size, void *ctx);
extern int         xbox_mods_walk(int mod, const char *sub, xbox_mods_walk_fn fn, void *ctx);
#ifdef _WIN32
extern int xbox_translate_path(const char *xbox_path, wchar_t *host_path_buf, unsigned long buf_size);
#else
extern int xbox_translate_path(const char *xbox_path, char *host_path_buf, uint32_t buf_size);
#endif

enum {
    TS2_PAK_NAME = 48,          /* a P4CK name's room, and as much as the lookups compare */
    TS2_PAK_RECORDS = 32,       /* at least the game's table (25) */
    TS2_PAK_FILE_MAX = 64 << 20
};
#define TS2_PAK_MOD_POS 0x80000000u   /* a mod file's position: no offset in any pak */

typedef struct Ts2ModFile {
    char     name[TS2_PAK_NAME];   /* its path in a pak, as the mod spells it */
    char     lower[TS2_PAK_NAME];  /* the same, lower case: what is compared */
    char     pak[96];              /* paks/<this>: "chr.pak", "arcade/l_101.pak" (lower
                                    * case); "" for files/ */
    char    *host;
    uint32_t size;
    int      mod;
    int      ref_len;              /* files/: chr.pak's copy's length; -1 if it has none */
    uint32_t guest_name;           /* copies in guest memory, made when first needed */
    uint32_t guest_data;
} Ts2ModFile;

typedef struct Ts2PakRec {
    uint32_t  dir, count;         /* the directory and count as last patched */
    uint32_t  buf, buf_bytes;     /* guest copy of a directory that gained entries */
    int       n, cap;             /* entries served from mods */
    uint32_t *entry;
    int      *file;
    uint32_t *pos;                /* what was written to each, to tell a re-read apart */
} Ts2PakRec;

static Ts2ModFile *g_ts2_mf;
static int         g_ts2_mf_count, g_ts2_mf_cap;
static int         g_ts2_paks_ready;
static int         g_ts2_paks_live;      /* some mounted entry is a mod's */
static Ts2PakRec   g_ts2_recs[TS2_PAK_RECORDS];

static void ts2_lower(char *out, size_t n, const char *in)
{
    size_t i;
    for (i = 0; in[i] && i + 1 < n; i++)
        out[i] = (char)(in[i] >= 'A' && in[i] <= 'Z' ? in[i] - 'A' + 'a' : in[i]);
    out[i] = 0;
}

static void ts2_mf_add(const char *name, const char *pak, const char *host,
                       unsigned long long size, int mod)
{
    Ts2ModFile *f;

    if (strlen(name) >= TS2_PAK_NAME || strlen(pak) >= sizeof f->pak) {
        fprintf(stderr, "[TS2-MODS] %s: a name in a pak is at most %d characters; left out\n",
                host, TS2_PAK_NAME - 1);
        return;
    }
    if (size > TS2_PAK_FILE_MAX) {
        fprintf(stderr, "[TS2-MODS] %s: over %d MB; left out\n", host, TS2_PAK_FILE_MAX >> 20);
        return;
    }
    if (g_ts2_mf_count == g_ts2_mf_cap) {
        int cap = g_ts2_mf_cap ? g_ts2_mf_cap * 2 : 256;
        Ts2ModFile *grown = (Ts2ModFile *)realloc(g_ts2_mf, (size_t)cap * sizeof *grown);
        if (!grown)
            return;
        g_ts2_mf = grown;
        g_ts2_mf_cap = cap;
    }
    f = &g_ts2_mf[g_ts2_mf_count];
    memset(f, 0, sizeof *f);
    snprintf(f->name, sizeof f->name, "%s", name);
    ts2_lower(f->lower, sizeof f->lower, name);
    ts2_lower(f->pak, sizeof f->pak, pak);
    f->host = (char *)malloc(strlen(host) + 1);
    if (!f->host)
        return;
    strcpy(f->host, host);
    f->size = (uint32_t)size;
    f->mod = mod;
    f->ref_len = -1;
    g_ts2_mf_count++;
}

static void ts2_mf_walk_files(const char *rel, const char *host, unsigned long long size, void *ctx)
{
    ts2_mf_add(rel, "", host, size, *(const int *)ctx);
}

/* paks/<pak path under data, ending .pak>/<path in that pak> */
static void ts2_mf_walk_paks(const char *rel, const char *host, unsigned long long size, void *ctx)
{
    const char *p = rel;

    for (;;) {
        const char *slash = strchr(p, '/');
        if (!slash)
            break;
        if (slash - p >= 4) {
            char ext[5];
            ts2_lower(ext, sizeof ext, slash - 4);
            if (!strncmp(ext, ".pak", 4)) {
                char pak[128];
                snprintf(pak, sizeof pak, "%.*s", (int)(slash - rel), rel);
                ts2_mf_add(slash + 1, pak, host, size, *(const int *)ctx);
                return;
            }
        }
        p = slash + 1;
    }
    fprintf(stderr, "[TS2-MODS] %s: under paks/ but not in a <name>.pak folder; left out\n", host);
}

/* By name, then mod (the first in RECOMP_MODS first), then paks/ before files/. */
static int ts2_mf_order(const void *pa, const void *pb)
{
    const Ts2ModFile *a = (const Ts2ModFile *)pa, *b = (const Ts2ModFile *)pb;
    int c = strcmp(a->lower, b->lower);

    if (c)
        return c;
    if (a->mod != b->mod)
        return a->mod < b->mod ? -1 : 1;
    if (!a->pak[0] != !b->pak[0])
        return a->pak[0] ? -1 : 1;
    return strcmp(a->pak, b->pak);
}

/* The first mod file of that (lower-case) name, or -1. */
static int ts2_mf_first(const char *lower)
{
    int lo = 0, hi = g_ts2_mf_count;

    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (strcmp(g_ts2_mf[mid].lower, lower) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < g_ts2_mf_count && !strcmp(g_ts2_mf[lo].lower, lower) ? lo : -1;
}

/* Which mod file serves `lower` in `pak`: the first, in RECOMP_MODS order,
 * that is paks/<pak>/'s, or files/'s where files/ applies. have: the pak
 * holds that name already, have_len long. may_add: files/ may add a name
 * to this pak. -1 for none. */
static int ts2_mf_pick(int first, const char *pak, int have, uint32_t have_len, int may_add)
{
    int i;

    for (i = first; i >= 0 && i < g_ts2_mf_count &&
                    !strcmp(g_ts2_mf[i].lower, g_ts2_mf[first].lower); i++) {
        const Ts2ModFile *f = &g_ts2_mf[i];
        if (f->pak[0]) {
            if (!strcmp(f->pak, pak))
                return i;
        } else if (have ? (f->ref_len < 0 || (uint32_t)f->ref_len == have_len) : may_add) {
            return i;
        }
    }
    return -1;
}

static int ts2_file_same(const char *a, const char *b, uint32_t size)
{
    FILE *fa = fopen(a, "rb"), *fb = fopen(b, "rb");
    char ba[65536], bb[65536];
    int same = fa && fb;

    while (same && size) {
        size_t n = size < sizeof ba ? size : sizeof ba;
        same = fread(ba, 1, n, fa) == n && fread(bb, 1, n, fb) == n && !memcmp(ba, bb, n);
        size -= (uint32_t)n;
    }
    if (fa) fclose(fa);
    if (fb) fclose(fb);
    return same;
}

/* chr.pak's lengths, as the game will see it (a mod's whole chr.pak if one
 * has it), for the files/ rule above. */
static void ts2_paks_reference(void)
{
    unsigned char head[20];
    uint32_t dir_off, count, names_off, names_len, k;
    unsigned char *names = NULL, *dir = NULL;
    FILE *f = NULL;
    int i, any = 0;

    for (i = 0; i < g_ts2_mf_count && !any; i++)
        any = !g_ts2_mf[i].pak[0];
    if (!any)
        return;
    {
#ifdef _WIN32
        wchar_t host[1024];
        if (xbox_translate_path("D:\\data\\chr.pak", host, 1024))
            f = _wfopen(host, L"rb");
#else
        char host[1024];
        if (xbox_translate_path("D:\\data\\chr.pak", host, sizeof host))
            f = fopen(host, "rb");
#endif
    }
    if (!f || fread(head, 1, sizeof head, f) != sizeof head || memcmp(head, "P8CK", 4)) {
        fprintf(stderr, "[TS2-MODS] cannot read chr.pak's directory: files/ replaces every "
                "copy of a name\n");
        if (f)
            fclose(f);
        return;
    }
    memcpy(&dir_off, head + 4, 4);
    memcpy(&count, head + 8, 4);
    memcpy(&names_off, head + 12, 4);
    memcpy(&names_len, head + 16, 4);
    names = (unsigned char *)malloc((size_t)names_len + 1);
    dir = (unsigned char *)malloc((size_t)count * 12 + 1);
    if (names && dir && count < 0x100000 && names_len < 0x1000000 &&
        !fseek(f, (long)names_off, SEEK_SET) && fread(names, 1, names_len, f) == names_len &&
        !fseek(f, (long)dir_off, SEEK_SET) && fread(dir, 1, (size_t)count * 12, f) == count * 12) {
        names[names_len] = 0;
        for (k = 0; k < count; k++) {
            uint32_t name_off, len;
            char lower[TS2_PAK_NAME];
            int first;
            memcpy(&name_off, dir + 12 * k, 4);
            memcpy(&len, dir + 12 * k + 4, 4);
            if (name_off >= names_len)
                continue;
            ts2_lower(lower, sizeof lower, (const char *)names + name_off);
            for (first = ts2_mf_first(lower); first >= 0 && first < g_ts2_mf_count &&
                                              !strcmp(g_ts2_mf[first].lower, lower); first++)
                if (!g_ts2_mf[first].pak[0])
                    g_ts2_mf[first].ref_len = (int)len;
        }
    }
    free(names);
    free(dir);
    fclose(f);
}

/* Two mods that supply the same name for the same pak with different
 * contents: the earlier one wins. New textures take ids from a hash of the
 * picture (ts2gltf, ts2kitbash), so for them this is a rare collision rather
 * than a choice, and worth a line. */
static void ts2_paks_collisions(void)
{
    int i, j;

    for (i = 0; i < g_ts2_mf_count; i++) {
        for (j = i + 1; j < g_ts2_mf_count && !strcmp(g_ts2_mf[j].lower, g_ts2_mf[i].lower); j++) {
            const Ts2ModFile *a = &g_ts2_mf[i], *b = &g_ts2_mf[j];
            int k, shown = 0, id;
            if (a->mod == b->mod || (a->pak[0] && b->pak[0] && strcmp(a->pak, b->pak)))
                continue;
            for (k = i + 1; k < j && !shown; k++)   /* reported against an earlier one */
                shown = g_ts2_mf[k].mod == a->mod && g_ts2_mf[k].mod != b->mod &&
                        !strcmp(g_ts2_mf[k].pak, a->pak);
            if (shown || (a->size == b->size && ts2_file_same(a->host, b->host, a->size)))
                continue;
            fprintf(stderr, "[TS2-MODS] %s: mod %d (%s) and mod %d (%s) both supply it for %s, "
                    "and they differ; mod %d's is used\n", a->lower, a->mod, xbox_mods_dir(a->mod),
                    b->mod, xbox_mods_dir(b->mod), a->pak[0] ? a->pak : b->pak[0] ? b->pak : "every pak",
                    a->mod);
            if (sscanf(a->lower, "textures/%d.xbt", &id) == 1 && id >= 8000 && id <= 9999)
                fprintf(stderr, "[TS2-MODS]   texture %d is a new id picked by hash in both: "
                        "rebuild one of the two mods to move it\n", id);
        }
    }
}

/* Index every mod's files/ and paks/, once. */
static void ts2_paks_init(void)
{
    int m, mods;

    if (g_ts2_paks_ready)
        return;
    g_ts2_paks_ready = 1;
    if (!k_ts2_paks.table)
        return;
    mods = xbox_mods_count();
    for (m = 0; m < mods; m++) {
        int before = g_ts2_mf_count, in_files;
        xbox_mods_walk(m, "paks", ts2_mf_walk_paks, &m);
        in_files = g_ts2_mf_count;
        xbox_mods_walk(m, "files", ts2_mf_walk_files, &m);
        if (g_ts2_mf_count > before)
            fprintf(stderr, "[TS2-MODS] mod %d (%s): %d files in paks/, %d in files/\n", m,
                    xbox_mods_dir(m), in_files - before, g_ts2_mf_count - in_files);
    }
    if (!g_ts2_mf_count)
        return;
    qsort(g_ts2_mf, (size_t)g_ts2_mf_count, sizeof *g_ts2_mf, ts2_mf_order);
    ts2_paks_reference();
    ts2_paks_collisions();
    fflush(stderr);
}

/* The mod file's bytes, up to n, into guest memory at dst. */
static uint32_t ts2_mf_load(const Ts2ModFile *f, uint32_t dst, uint32_t n)
{
    FILE *fp = fopen(f->host, "rb");
    size_t got = 0;

    if (n > f->size)
        n = f->size;
    if (fp) {
        got = fread(TS2_PTR8(dst), 1, n, fp);
        fclose(fp);
    }
    if (got != n)
        fprintf(stderr, "[TS2-MODS] %s: read %u of %u bytes\n", f->host, (unsigned)got, (unsigned)n);
    return (uint32_t)got;
}

typedef struct Ts2DirEnt {
    char     name[TS2_PAK_NAME];
    uint32_t name_va, len, pos, packed;
    int      file;               /* the mod file it serves, or -1 */
} Ts2DirEnt;

static int ts2_dirent_order(const void *pa, const void *pb)
{
    /* As the game's lookup compares (strncmp, so by unsigned bytes). */
    return strcmp(((const Ts2DirEnt *)pa)->name, ((const Ts2DirEnt *)pb)->name);
}

/* "host0:data/arcade/l_101.pak" -> "arcade/l_101.pak", lower case. */
static void ts2_pak_rel(const char *path, char *out, size_t n)
{
    char lower[160];

    ts2_lower(lower, sizeof lower, path);
    path = lower;
    if (!strncmp(path, "host0:", 6))
        path += 6;
    while (*path == '/' || *path == '\\')
        path++;
    if (!strncmp(path, "data/", 5) || !strncmp(path, "data\\", 5))
        path += 5;
    snprintf(out, n, "%s", path);
}

/* The record's directory still holds what was written to it. */
static int ts2_paks_intact(const Ts2PakRec *pr, uint32_t dir, uint32_t count, int p4)
{
    int k;

    if (pr->dir != dir || pr->count != count)
        return 0;
    for (k = 0; k < pr->n; k++)
        if (TS2_MEM32(pr->entry[k] + (p4 ? 0x30 : 8)) != pr->pos[k])
            return 0;
    return 1;
}

/* Puts the mods' files into record r's directory (r: a pak just mounted). */
static void ts2_paks_patch(int r)
{
    const Ts2Paks *P = &k_ts2_paks;
    uint32_t rec = P->table + 32u * (uint32_t)r;
    uint32_t count = TS2_MEM32(rec + 0x0C), base = TS2_MEM32(rec + 0x10);
    uint32_t p4dir = TS2_MEM32(rec + 0x14), p8dir = TS2_MEM32(rec + 0x18);
    int p4 = p4dir != 0, resident = base != 0;
    uint32_t dir = p4 ? p4dir : p8dir, esz = p4 ? 60u : 12u, target, k;
    Ts2PakRec *pr = &g_ts2_recs[r];
    Ts2DirEnt *ents;
    unsigned char *seen;
    char pak[160];
    int n = 0, replaced = 0, added = 0, i;

    if (!dir || count > 0x40000)
        return;
    if (pr->n && ts2_paks_intact(pr, dir, count, p4))
        return;
    ts2_pak_rel(TS2_PTR8(TS2_MEM32(rec + 0x1C)), pak, sizeof pak);
    ents = (Ts2DirEnt *)malloc(((size_t)count + (size_t)g_ts2_mf_count) * sizeof *ents);
    seen = (unsigned char *)calloc((size_t)g_ts2_mf_count + 1, 1);
    if (!ents || !seen) {
        free(ents);
        free(seen);
        return;
    }
    pr->n = 0;

    for (k = 0; k < count; k++) {
        uint32_t e = dir + k * esz;
        Ts2DirEnt *d = &ents[n++];
        char lower[TS2_PAK_NAME];
        int first;
        if (p4) {
            memcpy(d->name, TS2_PTR8(e), TS2_PAK_NAME);
            d->name[TS2_PAK_NAME - 1] = 0;
            d->name_va = 0;
            d->pos = TS2_MEM32(e + 0x30);
            d->len = TS2_MEM32(e + 0x34);
            d->packed = TS2_MEM32(e + 0x38);
        } else {
            d->name_va = TS2_MEM32(e);
            snprintf(d->name, sizeof d->name, "%s", TS2_PTR8(d->name_va));
            d->len = TS2_MEM32(e + 4);
            d->pos = TS2_MEM32(e + 8);
            d->packed = 0;
        }
        d->file = -1;
        ts2_lower(lower, sizeof lower, d->name);
        first = ts2_mf_first(lower);
        if (first >= 0) {
            seen[first] = 1;
            d->file = ts2_mf_pick(first, pak, 1, d->len, 0);
        }
    }
    /* Names the pak lacks. */
    for (i = 0; i < g_ts2_mf_count; i++) {
        int f;
        if (seen[i] || (i && !strcmp(g_ts2_mf[i].lower, g_ts2_mf[i - 1].lower)))
            continue;
        f = ts2_mf_pick(i, pak, 0, 0, !p4 && !resident);
        if (f < 0)
            continue;
        if (!p4 && !g_ts2_mf[f].guest_name)
            g_ts2_mf[f].guest_name = ts2_guest_string(g_ts2_mf[f].name);
        if (!p4 && !g_ts2_mf[f].guest_name)
            continue;
        memset(&ents[n], 0, sizeof ents[n]);
        snprintf(ents[n].name, sizeof ents[n].name, "%s", g_ts2_mf[f].name);
        ents[n].name_va = g_ts2_mf[f].guest_name;
        ents[n].file = f;
        n++;
        added++;
    }
    /* What each served entry says: the mod file's length, no packing, and a
     * position that is no offset in the pak (a pak read into memory: the
     * file's copy in guest memory, as an offset from the pak's). */
    for (i = 0; i < n; i++) {
        Ts2ModFile *f;
        if (ents[i].file < 0)
            continue;
        f = &g_ts2_mf[ents[i].file];
        if (resident) {
            if (!f->guest_data) {
                f->guest_data = xbox_HeapAlloc(f->size ? f->size : 16, 16);
                if (f->guest_data)
                    ts2_mf_load(f, f->guest_data, f->size);
            }
            if (!f->guest_data || ((f->guest_data - base) & 0xF)) {
                fprintf(stderr, "[TS2-MODS] data/%s: no room for %s in memory; left out\n",
                        pak, f->name);
                ents[i].file = -1;
                if ((uint32_t)i >= count) {    /* an added one: dropped */
                    ents[i--] = ents[--n];
                    added--;
                }
                continue;
            }
            ents[i].pos = f->guest_data - base;
        } else {
            ents[i].pos = TS2_PAK_MOD_POS | ((uint32_t)ents[i].file << 4);
        }
        ents[i].len = f->size;
        ents[i].packed = 0;
        if ((uint32_t)i < count)
            replaced++;
    }

    target = dir;
    if (added) {
        uint32_t bytes = (uint32_t)n * esz;
        if (pr->buf_bytes < bytes) {
            uint32_t buf = xbox_HeapAlloc(bytes + 64 * esz, 16);
            if (!buf) {
                fprintf(stderr, "[TS2-MODS] data/%s: no memory for %d added files\n", pak, added);
                n = (int)count;
                added = 0;
            } else {
                pr->buf = buf;
                pr->buf_bytes = bytes + 64 * esz;
            }
        }
        if (added) {
            target = pr->buf;
            if (!p4)
                qsort(ents, (size_t)n, sizeof *ents, ts2_dirent_order);
        }
    }
    for (i = 0; i < n; i++) {
        uint32_t e = target + (uint32_t)i * esz;
        if (target == dir && ents[i].file < 0)
            continue;              /* unchanged */
        if (p4) {
            if (target != dir) {
                memset(TS2_PTR8(e), 0, TS2_PAK_NAME);
                memcpy(TS2_PTR8(e), ents[i].name, strlen(ents[i].name));
            }
            TS2_MEM32(e + 0x30) = ents[i].pos;
            TS2_MEM32(e + 0x34) = ents[i].len;
            TS2_MEM32(e + 0x38) = ents[i].packed;
        } else {
            TS2_MEM32(e) = ents[i].name_va;
            TS2_MEM32(e + 4) = ents[i].len;
            TS2_MEM32(e + 8) = ents[i].pos;
        }
        if (ents[i].file >= 0) {
            if (pr->n == pr->cap) {
                int cap = pr->cap ? pr->cap * 2 : 64;
                uint32_t *ne = (uint32_t *)realloc(pr->entry, (size_t)cap * sizeof *ne);
                uint32_t *np = ne ? (uint32_t *)realloc(pr->pos, (size_t)cap * sizeof *np) : NULL;
                int *nf = np ? (int *)realloc(pr->file, (size_t)cap * sizeof *nf) : NULL;
                if (ne) pr->entry = ne;
                if (np) pr->pos = np;
                if (!nf)
                    break;
                pr->file = nf;
                pr->cap = cap;
            }
            pr->entry[pr->n] = e;
            pr->file[pr->n] = ents[i].file;
            pr->pos[pr->n] = ents[i].pos;
            pr->n++;
        }
    }
    if (target != dir) {
        TS2_MEM32(rec + (p4 ? 0x14 : 0x18)) = target;
        TS2_MEM32(rec + 0x0C) = (uint32_t)n;
    }
    pr->dir = target;
    pr->count = TS2_MEM32(rec + 0x0C);
    if (pr->n)
        g_ts2_paks_live = 1;
    if (replaced || added) {
        static int verbose = -1;
        if (verbose < 0)
            verbose = getenv("RECOMP_TS2_MODS_TRACE") && atoi(getenv("RECOMP_TS2_MODS_TRACE"));
        fprintf(stderr, "[TS2-MODS] data/%s: %d files from mods, %d of them added%s\n",
                pak, replaced + added, added, verbose ? "" : " (RECOMP_TS2_MODS_TRACE=1 lists them)");
        for (i = 0; verbose && i < pr->n; i++) {
            const Ts2ModFile *f = &g_ts2_mf[pr->file[i]];
            fprintf(stderr, "[TS2-MODS]   %s from mod %d (%s%s%s)\n", f->name, f->mod,
                    f->pak[0] ? "paks/" : "files/", f->pak, f->pak[0] ? "/" : "");
        }
        fflush(stderr);
    }
    free(ents);
    free(seen);
}

/* sub_00085DB0(path, read_into_memory, heap) mounts a pak and returns its
 * record (the last one; a P4CK pak mounted again reuses its own record and
 * still returns the last). Every record holding that path is looked at
 * afterwards; one whose directory still holds what was written is left. */
static void ts2_paks_mount(void (*mount)(void))
{
    const Ts2Paks *P = &k_ts2_paks;
    char path[160];
    uint32_t eax, count;
    int r;

    if (!g_ts2_paks_ready)
        ts2_paks_init();
    if (!g_ts2_mf_count || !P->table) {
        mount();
        return;
    }
    snprintf(path, sizeof path, "%s", TS2_PTR8(TS2_MEM32(g_esp + 4)));
    mount();
    eax = g_eax;
    count = TS2_MEM32(P->count);
    for (r = 0; r < (int)count && r < P->max && r < TS2_PAK_RECORDS; r++) {
        uint32_t name = TS2_MEM32(P->table + 32u * (uint32_t)r + 0x1C);
        if (name && !strcmp(TS2_PTR8(name), path))
            ts2_paks_patch(r);
    }
    g_eax = eax;
}

/* The mod file a directory entry serves, or -1: the record the lookup
 * named first, then the others. */
static int ts2_paks_file_of(uint32_t entry)
{
    const Ts2Paks *P = &k_ts2_paks;
    uint32_t count = TS2_MEM32(P->count), cur = TS2_MEM32(P->current);
    int first = cur >= P->table ? (int)((cur - P->table) / 32u) : -1, pass, r, k;

    for (pass = 0; pass < 2; pass++)
        for (r = pass ? 0 : first; r >= 0 && r < (int)count && r < TS2_PAK_RECORDS; r++) {
            const Ts2PakRec *pr = &g_ts2_recs[r];
            for (k = 0; k < pr->n; k++)
                if (pr->entry[k] == entry)
                    return pr->file[k];
            if (!pass)
                break;
        }
    return -1;
}

/* The entry the game's lookups give a name: P4CK paks first, as every
 * reader asks them. */
static uint32_t ts2_paks_find(uint32_t name)
{
    const Ts2Paks *P = &k_ts2_paks;
    uint32_t e;
    int pass;

    for (pass = 0; pass < 2; pass++) {
        g_esp -= 4;
        TS2_MEM32(g_esp) = name;
        g_esp -= 4;
        TS2_MEM32(g_esp) = 0;              /* return address: none */
        (pass ? P->find_p8 : P->find_p4)();
        g_esp += 4;                        /* the argument; the callee popped the return */
        e = g_eax;
        if (e)
            return e;
    }
    return 0;
}

/* sub_000864B0(name, buffer, size) reads a file from the mounted paks: up
 * to size bytes (all of size from a P4CK pak), the count read returned. A
 * mod's file is read from the mod instead. */
static void ts2_paks_read(void (*read)(void))
{
    uint32_t name, buf, size, e;
    int f;

    if (!g_ts2_paks_live || !TS2_MEM32(k_ts2_paks.count)) {
        read();
        return;
    }
    name = TS2_MEM32(g_esp + 4);
    buf = TS2_MEM32(g_esp + 8);
    size = TS2_MEM32(g_esp + 12);
    e = ts2_paks_find(name);
    f = e ? ts2_paks_file_of(e) : -1;
    if (f < 0) {
        read();
        return;
    }
    g_eax = ts2_mf_load(&g_ts2_mf[f], buf, size);
    g_esp += 4;                            /* ret */
}

/* sub_00086880(name, buffer, size) starts an overlapped read of a file in
 * the mounted paks (size rounded up to 2048) and returns non-zero once it
 * is under way; sub_00086970 polls it, and reports it done when no read is
 * pending. A mod's file is read there and then. */
static void ts2_paks_read_async(void (*start)(void))
{
    uint32_t name, buf, size, e;
    int f;

    if (!g_ts2_paks_live || !TS2_MEM32(k_ts2_paks.count)) {
        start();
        return;
    }
    name = TS2_MEM32(g_esp + 4);
    buf = TS2_MEM32(g_esp + 8);
    size = TS2_MEM32(g_esp + 12);
    e = ts2_paks_find(name);
    f = e ? ts2_paks_file_of(e) : -1;
    if (f < 0) {
        start();
        return;
    }
    ts2_mf_load(&g_ts2_mf[f], buf, (size + 0x7FFu) & ~0x7FFu);
    TS2_MEM32(k_ts2_paks.read_pending) = 0;
    g_eax = 1;
    g_esp += 4;                            /* ret */
}

/* ── TimeSplitters 2: VR research hooks ──────────────────────── */

/*
 * Game-side hooks a VR port needs (docs/vr/ts2-game-hooks.md): where the
 * view angles, eye, aim and weapons live. Every one is off unless its
 * switch is set, and then reads or writes only what its comment says. The
 * addresses are each release's k_ts2_vr, in config/<region>/overrides.inc;
 * a release whose table is zero has none of this.
 *
 *   RECOMP_TS2_VR_DUMP=<file>  append player 1's records (player, camera,
 *                              character, globals) to <file> once a frame,
 *                              for diffing against an input script
 */
typedef struct Ts2Vr {
    uint32_t players;        /* -> array of player records */
    uint32_t player_size;    /* stride of that array */
    uint32_t player_count;   /* number of local players (int) */
    uint32_t camera;         /* -> the camera being worked on */
    uint32_t cameras;        /* -> array of camera records */
    uint32_t camera_size;
    uint32_t camera_mode;    /* global camera mode (int) */
    uint32_t game_flags;     /* global flags word */
    uint32_t current;        /* -> the player being updated */
    uint32_t weapons;        /* weapon table, 0x240 bytes each, +0 name text id */
    uint32_t loadouts;       /* weapon slot table, 0x24 bytes each */
    uint32_t slot_count;
    uint32_t strings;        /* per-language string tables */
    uint32_t language;       /* current language index (int) */
    uint32_t slot_names;     /* text id of weapon slot 0's name; slot n is +n */
    uint32_t data, data_size; /* the XBE's .data and .bss, for RECOMP_TS2_VR_SNAP */
    uint32_t ticks;          /* float: game ticks this frame, 1.0 playing, 0.0 paused */
    uint32_t slot_info;      /* the slots' records, 0x48 each, +0 the name's text id (0: slot_names) */
    /* The HUD's ammo counter (ts2_vr_hud_ammo): its two calls (their return
     * addresses), the viewport record's pointer (+0 left, +4 right, +0x18
     * bottom) and the HUD's insets (left, top, right, bottom) it is laid out
     * from, its spent rounds (8 a player, 0x28 each, +0 time left) and the
     * ring's write cursor. */
    uint32_t hud_calls[2], viewport, hud_insets, hud_rounds, hud_round_cursor;
    /* The HUD's health and armour ring and its radar, on the wrist
     * (ts2_vr_hud_wrist): their calls' return addresses. */
    uint32_t wrist_calls[2];
} Ts2Vr;

extern const Ts2Vr k_ts2_vr;

/* camera_update (sub_00035930 in USA): the camera's update for a frame. It
 * builds the camera through camera_setup (ts2_camera_setup, widened in VR)
 * and then works out camera+0x268 as a constant / camera+0x324 (the field
 * of view in degrees, never widened) * the screen's height (0x00036D90):
 * the pixels a unit makes at distance 1, which sprites, glows and muzzle
 * flashes are sized by (read at 0x00133589-0x0013921D and 0x000AF5E3, among
 * others). Through a camera widened from 60 to 170 degrees that is twenty
 * times too large, and the sprites the eyes put back in the world came
 * back as large as rooms. So after a widened update it is scaled by the
 * ratio of the two projections, tan(fov/2) / tan(wide/2). */
static void ts2_vr_crouch_lift(void);

static int ts2_cam_axes(uint32_t cam, float r[3], float u[3], float f[3]);
static uint32_t ts2_vr_player(void);
static int ts2_vr_ok(uint32_t va, uint32_t n);

static void ts2_camera_update(void (*camera_update)(void))
{
    g_ts2_vr_px_scale = 0.0f;
    camera_update();
    ts2_vr_crouch_lift();
    if (xbox_vr_enabled() && k_ts2_vr.camera) {
        /* SpaceWarp's motion vectors (xbox_vr_set_title_camera): the camera
         * the eyes are drawn about, as this frame built it -- player 1's,
         * not a view going into a texture -- its position +0x27C and its
         * axes from its forward +0x2E4 (ts2_cam_axes, the same the rooms
         * from the head use). */
        uint32_t cam = TS2_MEM32(k_ts2_vr.camera), player = ts2_vr_player();
        float r[3], u[3], f[3], p[3];
        int k;

        if (cam && player && ts2_vr_ok(player, 0x10) && cam == TS2_MEM32(player + 8) &&
            ts2_vr_ok(cam, 0x300) && !ts2_cam_to_texture() && ts2_cam_axes(cam, r, u, f)) {
            for (k = 0; k < 3; k++)
                p[k] = TS2_MEMF(cam + 0x27C + 4u * (uint32_t)k);
            xbox_vr_set_title_camera(p, r, u, f);
        }
    }
    if (g_ts2_vr_px_scale > 0.0f && k_ts2_vr.camera) {
        uint32_t cam = TS2_MEM32(k_ts2_vr.camera);
        static int said;

        if (cam) {
            if (!said++)
                fprintf(stderr, "[TS2-VR] the camera's pixel scale %.4g x %.4f for its widened view\n",
                        (double)TS2_MEMF(cam + 0x268), (double)g_ts2_vr_px_scale);
            TS2_MEMF(cam + 0x268) *= g_ts2_vr_px_scale;
        }
        g_ts2_vr_px_scale = 0.0f;
    }
}

/* A guest pointer that is safe to read n bytes at: low RAM, or the
 * contiguous window at 0x80000000 (separate storage here, see xboxrecomp
 * xbox_memory_layout.h), where the game's heap records live. */
static int ts2_vr_ok(uint32_t va, uint32_t n)
{
    return (va >= 0x10000u && va + n <= 0x04000000u) ||
           (va >= 0x80000000u && va + n <= 0x84000000u);
}

/* Whether the camera being set up or drawn ([k_ts2_vr.camera]) is one whose
 * view the game draws into a corner of the screen and copies into a texture
 * -- its +0x21C bit 8 (set by USA sub_001B7C40; camera_draw ends with the
 * copy, sub_001B7CA0, when it is set): the remote view a script shows on
 * the HUD (Siberia's steam, sub_00036F70), monitors' pictures. */
static int ts2_cam_to_texture(void)
{
    uint32_t cam = k_ts2_vr.camera ? TS2_MEM32(k_ts2_vr.camera) : 0;

    return cam && ts2_vr_ok(cam, 0x220) && (TS2_MEM32(cam + 0x21C) & 8u) != 0;
}

void xbox_D3D8SetScreenInset(int on);  /* xboxrecomp d3d8_xbox.h */

/* camera_draw (USA sub_00033220, called by the level's frame at 0x000223E4
 * for each camera, the one at [k_ts2_vr.camera]). For a camera whose view
 * goes into a texture, the game clears the top-left 256x256 of the screen,
 * draws the camera's view there through a projection that puts it in that
 * corner (c58/c59), copies the corner into the texture (CopyRects), and
 * later clears the screen for the player's view. In VR that pass was given
 * the eyes like any 3D on the screen: the eyes' transform undid the corner
 * and spread the remote view over each eye through its lens, and the copy
 * took a corner of that -- Siberia's steam window showed a close-up of
 * rock that did not follow the head. Now the pass is the
 * screen's inset (xbox_D3D8SetScreenInset): drawn as the game draws it.
 * Single pass only (the Quest's): the two-pass replay (vr_single_pass 0,
 * or a device without multiview) does not record the inset, and still
 * gives these draws the eyes. */
static void ts2_camera_draw(void (*camera_draw)(void))
{
    int inset = xbox_vr_enabled() && ts2_cam_to_texture();
    float glow_mul = g_ts2_vr_glow_mul;

    if (inset) {
        xbox_D3D8SetScreenInset(1);
        /* Its glows at the game's own size: the player's widened camera
         * sets the growth (ts2_vr_glow_add) that the eyes shrink back, and
         * this pass is not given the eyes -- grown, a lamp's glow covered
         * the window. The remote camera is drawn before the
         * player's, so the player's growth is put back for that. */
        g_ts2_vr_glow_mul = 1.0f;
    }
    camera_draw();
    if (inset) {
        g_ts2_vr_glow_mul = glow_mul;
        xbox_D3D8SetScreenInset(0);
    }
}

static void ts2_vr_put(FILE *f, uint32_t va, uint32_t n)
{
    static const uint8_t zero[0x2000];
    uint32_t hdr[2] = { va, n };

    fwrite(hdr, 4, 2, f);
    if (ts2_vr_ok(va, n))
        fwrite((const uint8_t *)((uintptr_t)va + g_xbox_mem_offset), 1, n, f);
    else
        fwrite(zero, 1, n, f);
}

static void ts2_vr_dump(void)
{
    static FILE *f;
    static int   state = -1;
    static uint32_t frame;
    uint32_t players, player, chr, hdr[4];

    if (state < 0) {
        const char *v = getenv("RECOMP_TS2_VR_DUMP");

        state = 0;
        if (v && *v && k_ts2_vr.players && (f = fopen(v, "wb")) != NULL) {
            state = 1;
            fprintf(stderr, "[TS2-VR] dumping records to %s\n", v);
        }
    }
    if (state <= 0)
        return;
    frame++;
    players = TS2_MEM32(k_ts2_vr.players);
    player  = players;
    chr     = ts2_vr_ok(player, 0x200) ? TS2_MEM32(player + 0x1BC) : 0;
    hdr[0] = 0x52565354u;                        /* "TSVR" */
    hdr[1] = frame;
    hdr[2] = (uint32_t)clock();
    hdr[3] = 0;
    fwrite(hdr, 4, 4, f);
    ts2_vr_put(f, player, k_ts2_vr.player_size);
    ts2_vr_put(f, TS2_MEM32(k_ts2_vr.cameras), k_ts2_vr.camera_size);
    ts2_vr_put(f, chr, 0x400);
    ts2_vr_put(f, ts2_vr_ok(chr, 0x200) ? TS2_MEM32(chr + 0x124) : 0, 0x1800);
    ts2_vr_put(f, k_ts2_vr.game_flags & ~0xFFu, 0x100);
    ts2_vr_put(f, k_ts2_vr.camera_mode & ~0xFFu, 0x100);
    ts2_vr_put(f, k_ts2_vr.current & ~0xFFu, 0x200);
    fflush(f);
}

/*
 * The records, as read from the code (docs/vr/ts2-game-hooks.md has how
 * each was checked). Offsets inside the game's own structures: the same
 * code in every release as far as is known, checked in USA only.
 *
 * player (k_ts2_vr.players, 0xD3C each):
 *   +0x008 camera            +0x0F0 feet position (x, y up, z)
 *   +0x0FC eye position      +0x108 forward (unit), +0x124 up, +0x130 right
 *   +0x148 yaw (degrees, 0..360; forward = (sin yaw cos pitch, sin pitch,
 *          cos yaw cos pitch))
 *   +0x14C pitch (degrees, + up, clamped to +-[pitch_limit])
 *   +0x188/+0x18C yaw/pitch sway added on top (weapon bob, degrees)
 *   +0x158 movement state     +0x1BC character
 *   +0x1D4, +0x528 the two hands (0x354 each; +0x34 animation state,
 *          +0x48 fire mode, +0x54 fired this frame, +0xC4 muzzle object)
 *   +0x884 aim mode on        +0x88C/+0x890 crosshair target (-1..1)
 *   +0x894/+0x898 crosshair, smoothed (what is drawn and shot through)
 *   +0x8A0 auto-aim target    +0x8C0 aim point valid, +0x8C4 aim point
 * character (player+0x1BC) +0x124 -> the "arms" record:
 *   +0x0C8 weapon slot wanted +0x0CC weapon slot held
 *   +0x0D0, +0x408 the two gun slots (0x338 each; +0x30 weapon id,
 *          +0x34 + 4 * ammo type: rounds in the clip)
 *   +0x984 + 4 * slot: weapon slot owned
 *   +0xA2C + 4 * ammo type: ammo in reserve
 *   +0x1394 aim direction (unit), the way shots go without an aim point
 */
#define TS2P_EYE        0x0FCu
#define TS2P_FORWARD    0x108u
#define TS2P_YAW        0x148u
#define TS2P_PITCH      0x14Cu
#define TS2P_SWAY_YAW   0x188u
#define TS2P_SWAY_PITCH 0x18Cu
#define TS2P_STATE      0x158u
#define TS2P_CHR        0x1BCu
#define TS2P_HAND0      0x1D4u
#define TS2P_HAND1      0x528u
#define TS2P_AIM_HIT    0x8C0u
#define TS2C_ARMS       0x124u
#define TS2A_SLOT_WANT  0x0C8u
#define TS2A_SLOT_HELD  0x0CCu
#define TS2A_GUN0       0x0D0u
#define TS2A_GUN1       0x408u
#define TS2A_OWNED      0x984u
#define TS2A_AIM_DIR    0x1394u
#define TS2G_WEAPON     0x30u

static float ts2_vr_f(uint32_t va) { return TS2_MEMF(va); }

/* This console's first player's record, or 0 when there is none to read
 * (front end).
 *
 * The records ([players], [player_count] of them) are every player in the
 * level. Offline they are this console's: the first is player 1. In a
 * System Link game they are everyone in the session, in the session's
 * order, so on a console that joined, the first is the host's player. The
 * level's setup (sub_001430A0, USA) sets every record's +4 to -1, then
 * gives each of this console's players its number here (0 for the first,
 * the pad's player) and a camera at +8; the per-player update
 * (sub_00126E30) moves a record whose +4 is below 0 by what the network
 * says. So player 1 is the record whose +4 is 0. Taking the first record
 * put the head's view and the hands on the host's player, and the camera
 * drawn (this console's) never turned with the head. */
#define TS2P_LOCAL      0x004u
static uint32_t ts2_vr_player(void)
{
    uint32_t base = k_ts2_vr.players ? TS2_MEM32(k_ts2_vr.players) : 0, p = base, q;
    int32_t n = k_ts2_vr.player_count ? (int32_t)TS2_MEM32(k_ts2_vr.player_count) : 0, i;

    if (n > 16)
        n = 16;
    for (i = 0; i < n; i++) {
        q = base + (uint32_t)i * k_ts2_vr.player_size;
        if (!ts2_vr_ok(q, 0xD3C))
            break;
        if (TS2_MEM32(q + TS2P_LOCAL) == 0) {
            p = q;
            break;
        }
    }
    /* The front end keeps a player record too, without a character. */
    if (!ts2_vr_ok(p, 0xD3C) || n <= 0 || !ts2_vr_ok(TS2_MEM32(p + TS2P_CHR), 0x200))
        return 0;
    return p;
}

/* The player the game is updating now (it walks them one at a time). */
static uint32_t ts2_vr_current(void)
{
    return k_ts2_vr.current ? TS2_MEM32(k_ts2_vr.current) : 0;
}

static uint32_t ts2_vr_arms(uint32_t player)
{
    uint32_t chr = player ? TS2_MEM32(player + TS2P_CHR) : 0, arms;

    if (!ts2_vr_ok(chr, 0x200))
        return 0;
    arms = TS2_MEM32(chr + TS2C_ARMS);
    return ts2_vr_ok(arms, 0x1800) ? arms : 0;
}

/* The game's text for an id, from the strings it loaded for the language
 * in use (k_ts2_vr.strings: the per-language tables, k_ts2_vr.language:
 * the index). Empty when not found. */
static const char *ts2_vr_text(uint32_t id)
{
    uint32_t table, str;

    if (!k_ts2_vr.strings || id > 5000)
        return "";
    table = TS2_MEM32(k_ts2_vr.strings + 4 * TS2_MEM32(k_ts2_vr.language));
    if (!ts2_vr_ok(table, 4 * id + 4))
        return "";
    str = TS2_MEM32(table + 4 * id);
    return ts2_vr_ok(str, 64) ? (const char *)((uintptr_t)str + g_xbox_mem_offset) : "";
}

/* The game's name for its storage, "Xbox hard disk" (read only by
 * sub_001C2530, which seven places in the front end's menus call), as
 * "Quest Storage" in VR, wherever the in-game menus mention it. The text is
 * found by its English words (text 2408 in the USA release) and every
 * language's entry for it is pointed at a copy in guest memory, the game's
 * own strings left as they are. English has no other mention of the hard
 * disk. */
static void ts2_vr_storage_name(void)
{
    static const char k_was[] = "Xbox hard disk";
    uint32_t en, id, l;

    if (!k_ts2_vr.strings || !xbox_vr_enabled())
        return;
    en = TS2_MEM32(k_ts2_vr.strings);
    for (id = 1; id < 5000; id++) {
        uint32_t s;

        if (!ts2_vr_ok(en, 4 * id + 4))
            return;
        s = TS2_MEM32(en + 4 * id);
        if (ts2_vr_ok(s, sizeof k_was) && !memcmp(TS2_PTR8(s), k_was, sizeof k_was))
            break;
    }
    if (id >= 5000)
        return;
    for (l = 0; l < 5; l++) {
        uint32_t table = TS2_MEM32(k_ts2_vr.strings + 4 * l), s;

        if (!ts2_vr_ok(table, 4 * id + 4))
            break;                      /* the languages end at the first empty table */
        if ((s = ts2_guest_string("Quest Storage")) == 0)
            return;
        TS2_MEM32(table + 4 * id) = s;
    }
    fprintf(stderr, "[TS2] text %u (\"%s\") reads \"Quest Storage\" in %u language%s\n",
            (unsigned)id, k_was, (unsigned)l, l == 1 ? "" : "s");
}

/* A weapon slot's name as the game shows it ("Luger Pistol (x2)"). */
/* A slot's name, as the game names it (its pickup message, its weapon
 * list): the text id in the slot's record. "slot_names + slot", the old
 * rule, held for the first few slots only (slot 36, the Temporal Uplink,
 * read "Minigun"). */
static const char *ts2_vr_slot_name(uint32_t slot)
{
    if (slot >= k_ts2_vr.slot_count)
        return "-";
    if (k_ts2_vr.slot_info)
        return ts2_vr_text(TS2_MEM32(k_ts2_vr.slot_info + 0x48u * slot));
    if (!k_ts2_vr.slot_names)
        return "-";
    return ts2_vr_text(k_ts2_vr.slot_names + slot);
}

/* RECOMP_TS2_VR_TRACE=1: say what the hooks see -- state changes, each
 * shot, weapon switches, the owned weapons at the start of a level. */
static int ts2_vr_trace(void)
{
    static int t = -1;

    if (t < 0) {
        const char *v = getenv("RECOMP_TS2_VR_TRACE");

        t = (k_ts2_vr.players && v && *v && strcmp(v, "0")) ? 1 : 0;
    }
    return t;
}

static double ts2_vr_seconds(void) { return (double)clock() / CLOCKS_PER_SEC; }

/* ---- 1. View angles ----
 *
 * RECOMP_TS2_VR_VIEW=sweep   test pattern for head tracking: once in a
 *                            level, yaw swings 30 degrees either side of
 *                            where the player faced and pitch 20, every
 *                            frame, whatever the sticks do
 *
 * The player's view is player+0x148 yaw and +0x14C pitch, in degrees. The
 * look stick is added to them in stick_look (sub_00148A60 in USA: rate
 * [0x497138] = 160 and [0x49713C] = 80 degrees a second at full stick,
 * times fov/60, pitch clamped to +-[0x497104] = 40, pulled back to 0 while
 * walking when the profile has look-spring on). Then view_sway
 * (sub_00140E10 in USA) sets the sway (+0x188/+0x18C), and straight after
 * it returns the player update builds the forward vector from yaw + sway
 * and pitch + sway. Writing yaw and pitch there, and zeroing the sway, is
 * the last moment before forward, the camera, the culling and the aim are
 * derived from them, so all of them follow the written view and nothing
 * in the game clamps it again that frame. */
static int   g_ts2_vr_view = -1;     /* 0 off, 1 sweep */
static float g_ts2_vr_yaw0;
static int   g_ts2_vr_have_yaw0;

static int ts2_vr_view_mode(void)
{
    if (g_ts2_vr_view < 0) {
        const char *v = getenv("RECOMP_TS2_VR_VIEW");

        g_ts2_vr_view = (k_ts2_vr.players && v && !strcmp(v, "sweep")) ? 1 : 0;
        if (g_ts2_vr_view)
            fprintf(stderr, "[TS2-VR] view: the sweep test pattern drives yaw and pitch\n");
    }
    return g_ts2_vr_view;
}

/* What an external tracker would call each frame from view_sway: the view
 * player 1 is to have, in the game's degrees. */
static void ts2_vr_set_view(uint32_t player, float yaw, float pitch)
{
    while (yaw < 0.0f)    yaw += 360.0f;
    while (yaw >= 360.0f) yaw -= 360.0f;
    TS2_MEMF(player + TS2P_YAW) = yaw;
    TS2_MEMF(player + TS2P_PITCH) = pitch;
    TS2_MEMF(player + TS2P_SWAY_YAW) = 0.0f;
    TS2_MEMF(player + TS2P_SWAY_PITCH) = 0.0f;
}

/* In VR (xbox_vr_active): the view is the head's. The body's heading is
 * kept here in the game's degrees -- taken from the game when a level
 * starts, turned by the player's snap or smooth turns
 * (xbox_vr_take_turn) -- and the head's yaw and pitch relative to the
 * body are added. The game builds its forward vector, camera, culling and
 * aim from that, so walking goes where you look; the renderer is told the
 * camera follows the head (xbox_vr_set_camera_from_head). */
static float    g_ts2_vr_body_yaw;
static uint32_t g_ts2_vr_body_player;   /* the player record the heading is for */

/* Playing: camera mode 0 (not a cutscene, 9, or the front end, 8) and
 * the game's clock running (it stops while the Start menu is up). */
static int g_ts2_draw_only;     /* ts2_frame_ticks: the frame draws the world as it is */

/* Playing: not paused (its ticks 0.0) -- except a frame that only draws
 * (ts2_frame_ticks), whose ticks are 0 too. */
static int ts2_vr_playing(void)
{
    return k_ts2_vr.camera_mode && TS2_MEM32(k_ts2_vr.camera_mode) == 0 &&
           (!k_ts2_vr.ticks || TS2_MEMF(k_ts2_vr.ticks) != 0.0f || g_ts2_draw_only) &&
           !g_ts2_seccam;
}

static int ts2_vr_live(uint32_t player)
{
    return xbox_vr_active() && player && player == ts2_vr_player() && ts2_vr_playing();
}

static void ts2_vr_head_view(uint32_t player)
{
    float head_yaw, head_pitch, pitch;

    xbox_vr_head_angles(&head_yaw, &head_pitch);
    if (g_ts2_vr_body_player != player) {
        /* A new level (or a respawn into a new record): the body faces
         * where the game put the player, less where the head is turned. */
        g_ts2_vr_body_player = player;
        g_ts2_vr_body_yaw = ts2_vr_f(player + TS2P_YAW) - head_yaw * 57.29578f;
        (void)xbox_vr_take_turn();
    }
    g_ts2_vr_body_yaw += xbox_vr_take_turn() * 57.29578f;
    {
        /* Research (STATUS roadmap 14: turrets turned by the hands on their
         * handles): on a turret -- movement state 7, the turret at
         * character+0x1444 (set by its mount, sub_0015F800, which puts the
         * player at its +0x110), whose definition (+0x124) gives the limits
         * the player's update clamps the view to (0x0014911F: yaw within
         * +0x38/+0x3C of the turret's heading +0x74, pitch +0x30) -- once as
         * it is mounted, its record and definition as floats, and every two
         * seconds while on it, the view, the turret's heading and each hand
         * in the world and the camera's space: what the hands' control and
         * the hands on its handles are to be fitted to. */
        static uint32_t on_obj;
        static double next;
        uint32_t chr = TS2_MEM32(player + TS2P_CHR), obj = 0;
        if (TS2_MEM32(player + TS2P_STATE) == 7 && ts2_vr_ok(chr + 0x1444, 4))
            obj = TS2_MEM32(chr + 0x1444);
        if (obj && ts2_vr_ok(obj, 0x130)) {
            double t = ts2_vr_seconds();
            int k;
            if (obj != on_obj) {
                uint32_t def = TS2_MEM32(obj + 0x124);
                fprintf(stderr, "[TS2-VR] turret %08X mounted; its record as floats:", obj);
                for (k = 0; k < 0x130; k += 4)
                    fprintf(stderr, "%s%X:%g", k % 0x40 ? " " : "\n[TS2-VR]   ", (unsigned)k,
                            (double)TS2_MEMF(obj + (uint32_t)k));
                fprintf(stderr, "\n[TS2-VR] turret definition %08X:", def);
                for (k = 0; ts2_vr_ok(def, 0x80) && k < 0x80; k += 4)
                    fprintf(stderr, " %X:%g", (unsigned)k, (double)TS2_MEMF(def + (uint32_t)k));
                fprintf(stderr, "\n");
                next = 0.0;
            }
            if (t >= next) {
                float o[3], d[3], w[2][3];
                int ok[2];
                next = t + 2.0;
                for (k = 0; k < 2; k++)
                    ok[k] = ts2_vr_hand_world(player, k, 0.0f, w[k]);
                fprintf(stderr, "[TS2-VR] %.3f on the turret: view yaw %.1f pitch %.1f, its heading %.1f; "
                        "eye %.2f %.2f %.2f; hands (world) L %s%.2f %.2f %.2f R %s%.2f %.2f %.2f; weapon slot %d\n",
                        t, (double)ts2_vr_f(player + TS2P_YAW), (double)ts2_vr_f(player + TS2P_PITCH),
                        (double)TS2_MEMF(obj + 0x74), (double)ts2_vr_f(player + TS2P_EYE),
                        (double)ts2_vr_f(player + TS2P_EYE + 4), (double)ts2_vr_f(player + TS2P_EYE + 8),
                        ok[0] ? "" : "(lost) ", (double)w[0][0], (double)w[0][1], (double)w[0][2],
                        ok[1] ? "" : "(lost) ", (double)w[1][0], (double)w[1][1], (double)w[1][2],
                        ts2_vr_ok(TS2_MEM32(chr + 0x124), 0xD0) ? (int)TS2_MEM32(TS2_MEM32(chr + 0x124) + 0xCC) : -1);
                for (k = 0; k < 2; k++)
                    if (xbox_vr_hand_aim(k, o, d))
                        fprintf(stderr, "[TS2-VR]   hand %d in the camera's space: %.2f %.2f %.2f, aim %.2f %.2f %.2f\n",
                                k, (double)o[0], (double)o[1], (double)o[2], (double)d[0], (double)d[1],
                                (double)d[2]);
            }
        }
        on_obj = obj;
    }
    pitch = head_pitch * 57.29578f;
    if (pitch > 89.0f) pitch = 89.0f;
    if (pitch < -89.0f) pitch = -89.0f;
    ts2_vr_set_view(player, g_ts2_vr_body_yaw + head_yaw * 57.29578f, pitch);
}

static void ts2_vr_view_sway(void (*view_sway)(void))
{
    uint32_t player = ts2_vr_current();

    view_sway();
    if (ts2_vr_live(player)) {
        ts2_vr_head_view(player);
        xbox_vr_set_camera_from_head(1);
        return;
    }
    if (ts2_vr_view_mode() == 1 && player && player == ts2_vr_player()) {
        double t = ts2_vr_seconds();

        if (!g_ts2_vr_have_yaw0) {
            g_ts2_vr_yaw0 = ts2_vr_f(player + TS2P_YAW);
            g_ts2_vr_have_yaw0 = 1;
        }
        ts2_vr_set_view(player, g_ts2_vr_yaw0 + 30.0f * (float)sin(t * 1.5708),
                        20.0f * (float)sin(t * 2.0));
    }
}

/* ── VR: the world at the console's pace, drawn at the headset's ─────────
 *
 * TimeSplitters 2 steps its world once a frame by the vblanks gone by
 * since the last (frame_ticks, at least 1, at most 3; 0 only while
 * paused). Drawn at 90-120 frames a second in the headset that is a step
 * every frame and the world ran half as fast again; held to 60, every
 * other headset frame showed the last picture again and the head's motion
 * smeared (seen twice).
 *
 * So a frame with no vblank gone by is drawn and not stepped: its ticks
 * are 0, as the pause makes them, and the parts that step the world, the
 * players and their weapons are not run (ts2_world_step) -- the player's
 * own step is replaced by the head's view (ts2_player_step), so the camera
 * the game builds next follows the head and the smooth turn on every frame
 * drawn. The pad is held for such a frame (xbox_vr_hold_pad): it reads no
 * new press, and loses none. Only in a level in stereo; ts2_steady_world 0
 * turns it off (and the headset holds the game to 60 again), 2 does it
 * without VR too (a test on the PC: the frames and their steps counted). */
typedef struct {
    uint32_t vblank_now;        /* the vblank count this frame's ticks were taken at */
    uint32_t vblank_last;       /* ... and the last frame's */
    uint32_t delta;             /* the vblanks between, clamped (an int) */
    uint32_t ticks;             /* this frame's ticks (an int) */
    uint32_t delta_f, ticks_f;  /* the same as floats */
    uint32_t ticks_total;       /* the ticks added up */
} Ts2FrameClock;

static int g_ts2_in_frame;      /* inside the level's frame (ts2_level_frame) */
static int g_ts2_level_ran;     /* a level's frame ran since the last frame_ticks */
static int g_ts2_level_streak;  /* frames stepped in a level being played, in a row */
static int g_ts2_draw_only_last;    /* the frame before only drew too */
static int g_ts2_owed_on;           /* the ticks owed are being counted (ts2_frame_ticks) */
static double g_ts2_owed, g_ts2_owed_t;     /* ticks owed, and the clock when last counted */
static unsigned long g_ts2_ticks_n;         /* ticks stepped, for the 5-second line */
static unsigned long g_ts2_portal_calls[2];     /* room passes: stepped, drawn only */
static unsigned long g_ts2_frames_n, g_ts2_frames_drawn_only;
static double g_ts2_frames_t0;

/* Seconds on the wall clock (clock() is the process's CPU time). */
static double ts2_wall_seconds(void)
{
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* ── Gameplay: the game's own rules, set from the VR menu's GAMEPLAY page ──
 *
 * Player and enemy parameters. Every one is as the game is by default, and
 * each is a multiplier applied where the game itself decides the thing:
 *
 *   GAME SPEED     the world's ticks a second (ts2_frame_ticks: 60 times
 *                  this); below 1 the frames are held to 60 so the world
 *                  can be stepped less often than they are drawn
 *   DAMAGE TAKEN   a hit's amount on player 1, before the game takes it
 *                  (deal_damage, sub_000540C0); a hit of the player's whole
 *                  health and armour or more, or one with no attacker (a
 *                  scripted death), is left as it is
 *   DAMAGE DEALT   player 1's hits on characters that are not players and
 *                  not the game's friendlies ([[target+0x124]+8] == 1)
 *   AMMO           No reload: the gun's clip does not go down; Endless:
 *                  what is carried does not (the clip still runs out and
 *                  reloads) -- player 1's (sub_000B0540, reload sub_000AB9F0)
 *   MOVE SPEED     player 1's walking speed (player+0xC0, the stance's, for
 *                  the update), at most what keeps a frame's step within the
 *                  console's own largest (3 ticks at 6.25 a second: walls)
 *   ENEMY HEALTH   a character's health as it spawns (sub_00052550)
 *   REACTION TIME  the delay before an enemy acts on what it saw
 *                  (sub_0005D800, seconds): above 1, slower enemies
 *   AIM ERROR      the error an enemy adds to its gun's spread
 *                  (arms+0x1390, for its shot, sub_000B1040)
 *   SNOW           On / Off: the falling snow drawn or not (ts2_snow_draw;
 *                  Siberia's, story and arcade, and any level with snow)
 *   WEATHER ON LENS  Off / On: the weather's mist over the view
 *                  (ts2_weather_mist), and the rain drops and the snow that land on the
 *                  screen as on a camera's lens, while playing in the headset
 *                  (ts2_lens_weather); the rain and snow in the world stay
 *
 * Player 1's only, and only with one player on this console (split screen
 * would hand one player an edge). The enemies' for every character that
 * is not a player and not one of the game's friendlies.
 * Without a headset (research): RECOMP_TS2_GAME_SPEED, _DAMAGE_TAKEN,
 * _DAMAGE_DEALT, _AMMO (0-2), _MOVE_SPEED, _ENEMY_HEALTH, _REACTION,
 * _AIM_ERROR, each the multiplier itself; RECOMP_TS2_SNOW=0 or 1. Found
 * by a read of the lifted code; docs/vr/ts2-game-hooks.md, "Gameplay". */
enum { TS2_PLAY_SPEED, TS2_PLAY_SNOW, TS2_PLAY_TAKEN, TS2_PLAY_DEALT, TS2_PLAY_AMMO, TS2_PLAY_MOVE,
       TS2_PLAY_AI_HEALTH, TS2_PLAY_REACTION, TS2_PLAY_AIM, TS2_PLAY_LENS, TS2_PLAY_COUNT };
/* The knobs that only change what this player sees: theirs in a System Link
 * game too, and one whose 0 is a setting (as AMMO's is). */
#define TS2_PLAY_SEEN(i) ((i) == TS2_PLAY_SNOW || (i) == TS2_PLAY_LENS)
static const char *const k_ts2_x5a[5] = { "0.5x", "0.75x", "1x", "1.25x", "1.5x" };
static const char *const k_ts2_x5b[5] = { "0.25x", "0.5x", "1x", "1.5x", "2x" };
static const char *const k_ts2_x5c[5] = { "0.5x", "1x", "1.5x", "2x", "4x" };
static const char *const k_ts2_x5d[5] = { "0.5x", "0.75x", "1x", "1.5x", "2x" };
static const char *const k_ts2_x5e[5] = { "0.5x", "1x", "1.5x", "2x", "3x" };
static const char *const k_ts2_ammo_names[3] = { "Normal", "No reload", "Endless" };
static const char *const k_ts2_on_off[2] = { "On", "Off" };
static const char *const k_ts2_off_on[2] = { "Off", "On" };
/* A System Link game: the rules as the game has them. The rows of the
 * GAMEPLAY page (but SNOW, which only changes what this player sees), its
 * CHEATS card's cheats and LIMB LOSS change the game on this console alone,
 * and in a game others are playing too that is a different game for each
 * of them: a faster world, more damage, enemies that fall apart on one
 * screen and stand on another. So while the game's own network code is at
 * work (xboxrecomp: this console's card sent a frame in the last ten
 * seconds -- a lobby, a match; longer than the VR menu's five, so that a
 * level loading does not let a rule back in for its first frames) they are
 * as the game is, whatever the rows or the environment say, and the rows
 * show that in place of their value (xbox_vr_row_lock). Their choices are
 * kept and are in force again when the game is over. ALL ENEMIES ARE and
 * the RANDOMIZER are Story's, which System Link does not play. */
extern int xbox_NetGameActive(unsigned within_ms);
#define TS2_NET_GAME_MS 10000u
/* The game's own word for it, where the release's is known: a flag that is
 * 1 from the network game's start (USA sub_00123670, the network driver's
 * start, which the host's lobby and a join both come through) until it is
 * shut down (sub_00126A80, from the lobby's Cancel and the menus' way out),
 * and 0 before and after. The game tests it in 81 places (sub_00127620: "if
 * there is a network game, end it"). Better than the card's traffic, which
 * stops while a host waits alone in its lobby (one frame sent in the
 * minute before anyone joined) and so let the rows back in, and would have
 * let the VR menu hold a host its friends were about to find. */
typedef struct {
    uint32_t game;              /* 1 while a network game is up */
} Ts2Net;
extern const Ts2Net k_ts2_net;
static int g_ts2_net_game;              /* set once a frame (ts2_play_note) */
static const char k_ts2_net_locked[] = "Off: network game";
static const char k_ts2_net_why[] =
    "Changes the game on this headset only. In a System Link game everyone has to play the "
    "same game, so it is off while one lasts and comes back by itself afterwards.";

/* LIMB LOSS, a test on the DEVELOPER page for now: RECOMP_TS2_LIMB_LOSS=1
 * over the menu. */
static const char *const k_ts2_gore_names[2] = { "Undead", "All" };
static float g_ts2_limb_loss;
static int ts2_limb_loss_on(void)
{
    static int env = -1;
    if (env < 0) {
        const char *v = getenv("RECOMP_TS2_LIMB_LOSS");
        env = v && *v ? (atoi(v) > 0 ? 1 : 0) + 1 : 0;   /* 0 none, 1 off, 2 on */
    }
    if (g_ts2_net_game)
        return 0;                       /* a System Link game: as the game is */
    return env ? env == 2 : g_ts2_limb_loss > 0.5f;
}
static const struct {
    const char *heading, *label, *env;
    const char *const *names;
    int count, as_is;
    float values[5];
} k_ts2_play[TS2_PLAY_COUNT] = {
    { "WORLD", "GAME SPEED", "RECOMP_TS2_GAME_SPEED", k_ts2_x5a, 5, 2, { 0.5f, 0.75f, 1.0f, 1.25f, 1.5f } },
    { "WORLD", "SNOW", "RECOMP_TS2_SNOW", k_ts2_on_off, 2, 0, { 1.0f, 0.0f } },
    { "YOU", "DAMAGE TAKEN", "RECOMP_TS2_DAMAGE_TAKEN", k_ts2_x5b, 5, 2, { 0.25f, 0.5f, 1.0f, 1.5f, 2.0f } },
    { "YOU", "DAMAGE DEALT", "RECOMP_TS2_DAMAGE_DEALT", k_ts2_x5c, 5, 1, { 0.5f, 1.0f, 1.5f, 2.0f, 4.0f } },
    { "YOU", "AMMO", "RECOMP_TS2_AMMO", k_ts2_ammo_names, 3, 0, { 0.0f, 1.0f, 2.0f } },
    { "YOU", "MOVE SPEED", "RECOMP_TS2_MOVE_SPEED", k_ts2_x5a, 5, 2, { 0.5f, 0.75f, 1.0f, 1.25f, 1.5f } },
    { "ENEMIES", "ENEMY HEALTH", "RECOMP_TS2_ENEMY_HEALTH", k_ts2_x5d, 5, 2, { 0.5f, 0.75f, 1.0f, 1.5f, 2.0f } },
    { "ENEMIES", "REACTION TIME", "RECOMP_TS2_REACTION", k_ts2_x5d, 5, 2, { 0.5f, 0.75f, 1.0f, 1.5f, 2.0f } },
    { "ENEMIES", "AIM ERROR", "RECOMP_TS2_AIM_ERROR", k_ts2_x5e, 5, 1, { 0.5f, 1.0f, 1.5f, 2.0f, 3.0f } },
    { "WORLD", "WEATHER ON LENS", "RECOMP_TS2_LENS_WEATHER", k_ts2_off_on, 2, 0, { 0.0f, 1.0f } },
};
static void ts2_rando_menu(void);   /* the Story randomizer's page (below) */
static float g_ts2_play_at[TS2_PLAY_COUNT];     /* the menu's choice of each */
static float g_ts2_play_env[TS2_PLAY_COUNT];    /* set by the environment: the value itself (0: none) */

static void ts2_play_init(void)
{
    static int done;
    int i;

    if (done)
        return;
    done = 1;
    if (xbox_vr_enabled() || getenv("RECOMP_VR_MENU_PREVIEW") || getenv("RECOMP_TS2_MAPGEN")) {
        ts2_rando_menu();               /* the RANDOMIZER page (below) */
        ts2_mapgen_menu();              /* the MAPMAKER page (below) */
        xbox_vr_set_menu_tick(ts2_menu_tick);   /* the game is held while the menu is open */
        /* The NETWORK page, the toolkit's: TimeSplitters 2 has System Link
         * (Arcade, System Link: up to four players a console, sixteen in a
         * game), and in a headset there is no launcher to set a session
         * with, so here it is played by IP address, peer to peer. */
        xbox_vr_network_page();
        xbox_vr_menu_choice("LIMB LOSS", &g_ts2_limb_loss, k_ts2_gore_names, 2);   /* DEVELOPER */
        /* The Homing Launcher's lock-on markers, in the world (ts2_vr_lock_marks). */
        xbox_vr_page_option_at(XBOX_VR_PAGE_HUD, "HOMING LAUNCHER", "LOCK-ON OPACITY", &g_ts2_lock_opacity,
                               0.0f, 100.0f, 10.0f);
        xbox_vr_row_help_at(XBOX_VR_PAGE_HUD, "LOCK-ON OPACITY",
                            "How solid the Homing Launcher's lock-on markers are over their "
                            "targets, in percent. 0 hides them.");
        xbox_vr_row_lock("LIMB LOSS", &g_ts2_net_game, k_ts2_net_locked);
    }
    ts2_vr_storage_name();              /* "Xbox hard disk" reads "Quest Storage" (VR only) */
    for (i = 0; i < TS2_PLAY_COUNT; i++) {
        const char *v = getenv(k_ts2_play[i].env);
        g_ts2_play_at[i] = (float)k_ts2_play[i].as_is;
        if (v && *v)
            g_ts2_play_env[i] = (float)atof(v) > 0.0f || i == TS2_PLAY_AMMO || TS2_PLAY_SEEN(i)
                                ? (float)atof(v) + 1e-6f : 0.0f;
        if (TS2_PLAY_SEEN(i) && !k_ts2_snow[0])
            continue;                           /* not hooked in this release */
        if (xbox_vr_enabled() || getenv("RECOMP_VR_MENU_PREVIEW")) {
            xbox_vr_play_choice(k_ts2_play[i].heading, k_ts2_play[i].label, &g_ts2_play_at[i],
                                k_ts2_play[i].names, k_ts2_play[i].count);
            /* Help and the lock for this page's row alone: the MAPMAKER page
             * has an AMMO of its own (ITEMS), which is about the map's
             * pickups, says so, and is not locked by a network game. */
            if (!TS2_PLAY_SEEN(i)) {            /* in a System Link game: as the game is */
                xbox_vr_row_lock_at(XBOX_VR_PAGE_GAMEPLAY, k_ts2_play[i].label, &g_ts2_net_game,
                                    k_ts2_net_locked);
                xbox_vr_row_help_at(XBOX_VR_PAGE_GAMEPLAY, k_ts2_play[i].label, k_ts2_net_why);
            }
            if (i == TS2_PLAY_LENS)
                xbox_vr_row_help_at(XBOX_VR_PAGE_GAMEPLAY, k_ts2_play[i].label,
                                    "Rain drops and snow that land on the screen, as on a camera's lens, "
                                    "and the weather's mist across the view. Off: left out while you play, "
                                    "where there is no lens in front of your eyes. The rain and snow "
                                    "falling in the world stay, and so does the game on the big screen.");
        }
    }
    if (xbox_vr_enabled() || getenv("RECOMP_VR_MENU_PREVIEW")) {
        /* After the RULES page's own rows, so that its cards come in
         * this order: theirs, THROWING's (WEAPONS), then the cheats'. A
         * page's cards are in the order their first rows were added; the
         * game's options' WEAPON CHANGE joins YOU there. */
        (void)ts2_vr_throwing_by_hand();
        (void)ts2_vr_reload_per_gun();  /* ... and TWO-GUN RELOAD, beside it */
        ts2_cheats_menu();              /* GAMEPLAY's CHEATS (below) */
        ts2_options_menu();             /* GENERAL, HUD and GAMEPLAY rows (below) */
    }
}

/* A knob's value now: the environment's, else the menu's choice. */
static float ts2_play(int i)
{
    int at;

    ts2_play_init();
    if (g_ts2_net_game && !TS2_PLAY_SEEN(i))    /* a System Link game: as the game is */
        return k_ts2_play[i].values[k_ts2_play[i].as_is];
    if (g_ts2_play_env[i] > 0.0f)
        return g_ts2_play_env[i] - 1e-6f;
    at = (int)(g_ts2_play_at[i] + 0.5f);
    if (at < 0 || at >= k_ts2_play[i].count)
        at = k_ts2_play[i].as_is;
    return k_ts2_play[i].values[at];
}

/* Once a frame: a knob that changed is said in the log. */
static void ts2_play_note(void)
{
    static float last[TS2_PLAY_COUNT];
    static int seen;
    int i;

    {
        /* A System Link game, or not, for this frame's rules. RECOMP_TS2_
         * NET_GAME=1 says there is one (research: the lock seen with nobody
         * to play against, and in the menu's preview). */
        static int forced = -1;
        int net;
        if (forced < 0) {
            const char *v = getenv("RECOMP_TS2_NET_GAME");
            forced = v && *v && atoi(v) > 0;
        }
        net = forced || (k_ts2_net.game ? TS2_MEM32(k_ts2_net.game) != 0
                                        : xbox_NetGameActive(TS2_NET_GAME_MS));
        xbox_vr_network_game(net);      /* the VR menu does not hold the game in one */
        if (net != g_ts2_net_game)
            fprintf(stderr, "[TS2] %s\n", net
                    ? "a System Link game: the GAMEPLAY rows, the cheats and limb loss are as "
                      "the game is while it lasts"
                    : "the System Link game is over: the GAMEPLAY rows, the cheats and limb loss "
                      "are the menu's again");
        g_ts2_net_game = net;
    }
    for (i = 0; i < TS2_PLAY_COUNT; i++) {
        float v = ts2_play(i);
        if (seen && v == last[i])
            continue;
        if (seen || v != k_ts2_play[i].values[k_ts2_play[i].as_is])
            fprintf(stderr, "[TS2] gameplay: %s %g%s\n", k_ts2_play[i].label, (double)v,
                    /* WEATHER ON LENS starts Off, which is not the game's */
                    v == k_ts2_play[i].values[k_ts2_play[i].as_is] && i != TS2_PLAY_LENS
                    ? " (as the game is)" : "");
        last[i] = v;
    }
    seen = 1;
}

/* SNOW Off: the weather's two snow-only draws left out -- the flakes in the
 * world with their mist and Siberia's doorway haze (USA sub_001B1550, from
 * the weather's world draw), and the flakes and spray on the lens with the
 * white tint (sub_001B4740, from its overlay). The snow is still set up and
 * updated (its setup draws the game's main random numbers, which the AI
 * shares; the wind it updates others read), so it can be switched either
 * way in a level. The lens draw also turns on the view's snow glare (its
 * post-effect record +0x54 = 2), which the game clears every tick
 * (sub_000CB320); a frame drawn with no tick (paused) keeps it, so a 2 is
 * put back off here. Leaving out the lens's spray also leaves out its draws
 * of the game's second, cosmetic random numbers (0x003EF8D4), which a
 * burning character's status also draws: harmless. Both take no
 * arguments: left out by returning. */
/* WEATHER ON LENS: rain and snow falling onto the camera's lens, which
 * makes no sense in VR. The weather draws twice: into
 * the world (USA sub_001B4160: the rain's sub_001B2FD0, the snow's
 * sub_001B1550, a third kind's sub_001B1130), and an overlay on the screen
 * as on a lens (sub_001B48F0: the rain's sub_001B3FD0 -- its drops and
 * streaks, sub_001B3AC0 and sub_001B0A80, and the view's glare, post-effect
 * record +0x54 = 1 -- and the snow's sub_001B4740: its flakes and spray, a
 * white tint, the glare 2). In the headset the overlay is a sheet of drops
 * across the view with nothing it could be on. So while the game is shown
 * in stereo (ts2_vr_stereo_now: play, and a cutscene seen first person) the
 * two lens draws are left out, unless the row is On; on a flat screen, and
 * on VR's big screen (a cutscene is a film, a security camera has a lens),
 * they are the game's. RECOMP_TS2_LENS_WEATHER=0 or 1 says so outright,
 * headset or not.
 *
 * The rain's lens draw is three things, all left out with it: the drops
 * and streaks (sub_001B3AC0, sub_001B0A80, when the view's [0x00488184 +
 * 4 * view] is set), a grey-blue sheet over the whole view whose alpha is
 * how wet the lens is (sub_001B7450, colour 0x737A7F, [0x004881C4 + 4 *
 * view]), and the view's glare with the phase it runs at (record +0x18).
 *
 * What is left out with them: the lens's own state, and its draws of the
 * game's second, cosmetic random numbers (0x003EF8D4: sub_00166FF0 and
 * sub_00167010; the main ones, sub_00166F80, which the AI shares, are not
 * drawn there). The glare is cleared here as SNOW Off clears it: the game
 * clears it every tick, and a frame drawn with no tick would keep it.
 * 1: the lens draws are made. */
static int ts2_lens_weather(void)
{
    ts2_play_init();
    if (g_ts2_play_env[TS2_PLAY_LENS] > 0.0f)
        return ts2_play(TS2_PLAY_LENS) >= 0.5f;
    if (!ts2_vr_stereo_now())
        return 1;
    return ts2_play(TS2_PLAY_LENS) >= 0.5f;
}

/* The views' glare of one kind (rain 1, snow 2) put off. */
static void ts2_lens_glare_off(uint32_t kind)
{
    int c;

    if (k_ts2_snow[0])
        for (c = 0; c < 4; c++) {
            uint32_t fx = k_ts2_snow[0] + 0x94u * (uint32_t)c + 0x54u;
            if (TS2_MEM32(fx) == kind)
                TS2_MEM32(fx) = 0;
        }
}

static void ts2_lens_said(const char *what)
{
    static unsigned said;
    unsigned bit = what[0] == 'r' ? 1u : 2u;

    if (said & bit)
        return;
    said |= bit;
    fprintf(stderr, "[TS2] VR: the %s on the lens left out while playing in the headset (the "
            "GAMEPLAY page's WEATHER ON LENS, Off)\n", what);
}

static void ts2_snow_draw(void (*draw)(void), int lens)
{
    if (ts2_play(TS2_PLAY_SNOW) >= 0.5f && (!lens || ts2_lens_weather())) {
        draw();
        return;
    }
    if (lens) {
        ts2_lens_glare_off(2);
        if (ts2_play(TS2_PLAY_SNOW) >= 0.5f)
            ts2_lens_said("snow");
    }
    g_esp += 4;
}

/* The rain's lens draw (USA sub_001B3FD0, no arguments): left out by
 * returning, as the snow's. */
static void ts2_rain_lens(void (*draw)(void))
{
    if (ts2_lens_weather()) {
        draw();
        return;
    }
    ts2_lens_glare_off(1);
    ts2_lens_said("rain");
    g_esp += 4;
}

/* The weather's mist (USA sub_001B0160, no arguments): four blended
 * layers of one texture (0xA4) stretched over the whole screen, drawn with
 * the weather in the world -- at the end of the rain's draw (from
 * 0x001B3AA6) and twice in the snow's (0x001B1DAF, 0x001B1DE3) -- not with
 * the lens's overlay, so leaving that out left it. It is 2D over the whole
 * screen: in the headset it is painted flat across the view and turns with
 * the head, a haze with nothing it could be in. Left out as the lens's
 * draws are (ts2_lens_weather: playing in stereo with WEATHER ON LENS
 * Off); the rain's streaks and the snow's flakes in the world stay. Left
 * out by returning. */
static void ts2_weather_mist(void (*draw)(void))
{
    static int said;

    if (ts2_lens_weather()) {
        draw();
        return;
    }
    if (!said++)
        fprintf(stderr, "[TS2] VR: the weather's mist over the view left out while playing in the "
                "headset (the GAMEPLAY page's WEATHER ON LENS, Off)\n");
    g_esp += 4;
}

/* One player on this console: the player knobs apply. */
static int ts2_play_solo(void)
{
    return k_ts2_vr.player_count && TS2_MEM32(k_ts2_vr.player_count) == 1;
}

/* The VR menu's FRAME RATE. Full: a frame is drawn for every headset frame
 * it can be, the world stepped 60 times a second among them. Steady 60:
 * the game draws 60 frames a second, each a step, and the headset shows
 * each for two of its own (at 120 Hz), turning it with the head. Auto
 * (as it comes): full while the headset's rate is holding, steady where
 * it is not -- where a frame's work does not quite fit, the full rate's
 * frames come one and two headset frames apart by turns, which judders
 * more than an even 60 (xbox_vr_full_rate_holds says which, frame by
 * frame).
 * Steady 60 is where it starts (it was Auto, never run in the headset as
 * the default): it is what every measured session ran, it is what
 * SpaceWarp needs -- the runtime makes the frame between only for a title
 * held to 60 in 120 Hz -- and at 72 and 90 Hz Auto is always Full, a frame
 * every 13.9 or 11.1 ms that the open levels' 9-17 ms of CPU a frame does
 * not fit. The row is also named to the runtime (xbox_vr_menu_rate_choice),
 * so a headset's own preset on the GRAPHICS page sets it with the rest. */
enum { TS2_RATE_STEADY, TS2_RATE_FULL, TS2_RATE_AUTO };
static const char *const k_ts2_rate_names[3] = { "Steady 60", "Full", "Auto" };
static float g_ts2_frame_rate = (float)TS2_RATE_STEADY;

static int ts2_vr_scenes_mode(void);

static int ts2_steady_world(void)
{
    static int v = -1;
    if (v < 0) {
        const char *s = recomp_config_lookup("RECOMP_TS2_STEADY_WORLD", "ts2_steady_world");
        v = s && *s ? atoi(s) : 1;
        s = getenv("RECOMP_TS2_FRAME_RATE");        /* research: 0 steady, 1 full, 2 auto */
        if (s && *s >= '0' && *s <= '2')
            g_ts2_frame_rate = (float)(*s - '0');
        if (xbox_vr_enabled() || getenv("RECOMP_VR_MENU_PREVIEW")) {  /* ... or to see the row without a headset */
            xbox_vr_menu_icon(k_ts2_menu_icon, TS2_MENU_ICON_SIZE);   /* the top bar's mark */
            xbox_vr_menu_link("github.com/koolandfresh/TimeSplitters-2-VR");  /* the project's home, in the foot */
            xbox_vr_menu_choice("FRAME RATE", &g_ts2_frame_rate, k_ts2_rate_names, 3);
            xbox_vr_menu_rate_choice(&g_ts2_frame_rate, (float)TS2_RATE_STEADY, (float)TS2_RATE_FULL,
                                     (float)TS2_RATE_AUTO);
        }
        (void)ts2_vr_scenes_mode();     /* its row on the DEVELOPER page, from the start */
        (void)ts2_vr_cutscenes_mode();  /* ... and CUTSCENES' */
        ts2_play_init();                /* the RULES page's rows */
        (void)ts2_vr_throwing_by_hand();  /* ... and THROWING, after them (WEAPONS) */
        (void)ts2_vr_reload_per_gun();    /* ... and TWO-GUN RELOAD */
        fprintf(stderr, "[TS2] the world stepped at the console's pace while drawn faster: %s\n",
                v == 3 ? "every other level frame, without VR too (a test)" : v == 2 ? "on, without VR too (a test)" : v ? "on in VR" : "off");
    }
    return v;
}

/* frame_ticks: the original, then a frame with no vblank gone by made one
 * that draws without stepping. */
static void ts2_frame_ticks(void (*frame_ticks)(void), const Ts2FrameClock *k)
{
    int mode = ts2_steady_world(), paced = 0, held = 0, want = -1;
    int rate = (int)(g_ts2_frame_rate + 0.5f);      /* the menu's choice, as it is now */
    double speed = ts2_play(TS2_PLAY_SPEED);        /* GAMEPLAY's GAME SPEED */
    uint32_t ticks;

    ts2_play_note();
    frame_ticks();
    g_ts2_draw_only = 0;
    ticks = TS2_MEM32(k->ticks);
    /* Only between a level's frames: the front end and a level's setup go
     * through here too, and some of that cannot take 0 (on the PC, with it
     * everywhere, a setup's allocation faulted). */
    /* ... and only in a level being played: a player there, and a second
     * of its frames stepped as usual first (at the boot logos it faulted). */
    {
        int in_level = g_ts2_level_ran && g_ts2_frame_camera && !g_ts2_frame_front_end &&
                       ts2_vr_player() != 0 && ts2_vr_playing() &&
                       (mode >= 2 || (xbox_vr_enabled() && xbox_vr_mode() == XBOX_VR_MODE_STEREO));
        g_ts2_level_streak = in_level ? g_ts2_level_streak + (ticks ? 1 : 0) : 0;
        paced = mode && in_level && g_ts2_level_streak > 60;
        /* The menu's FRAME RATE: steady, or Auto while the headset's rate
         * is not holding, every frame steps the world and the runtime
         * holds them to an even 60 -- the ticks still by the clock, below.
         * (Not the every-other-frame test; without a headset the rate
         * always holds, and RECOMP_TS2_FRAME_RATE=0 is how steady is
         * tried there.) */
        /* (Slower than the game, the frames are held too: at the full
         * rate a frame that only draws must have one that steps after it,
         * so 120 frames a second could never step the world under 60
         * times; held to 60 it can, to 30.) */
        if (paced && (mode == 1 || mode == 2) &&
            (rate == TS2_RATE_STEADY || speed < 0.99 ||
             (rate == TS2_RATE_AUTO && !xbox_vr_full_rate_holds()))) {
            paced = 0;
            held = 1;
            {
                static int said;
                if (!said++)
                    fprintf(stderr, "[TS2] a level's frames held to 60, each a step (FRAME RATE %s): "
                            "the first\n", rate == TS2_RATE_STEADY ? "Steady 60" : "Auto");
            }
        }
        if (!paced && !held)
            ticks = 0;
        /* The runtime is told, frame by frame: while this keeps the world's
         * pace it shows each frame as soon as it is ready; otherwise (the
         * front end, a cutscene, the pause menu, a level's first second)
         * every frame steps the world, and the runtime holds them to 60 a
         * second, or menus and cutscenes ran at the headset's rate. */
        if (xbox_vr_enabled())
            xbox_vr_set_world_paced(paced);
    }
    /* The ticks owed, by the clock: 60 a second, counted here. The game's
     * own count is the vblanks since its last frame, never under one, and a
     * frame that had to step with none gone by (never two frames without a
     * step in a row: the frame's pool, sub_000E9FE0, is two halves swapped
     * every level frame, sub_000E9F90, and the last step's bones are in the
     * half a second such frame would write over) stepped a tick the next
     * vblank then gave again: at 120 frames a second the world ran 63-72
     * ticks a second (the headset's log). Here a tick stepped early
     * is owed back, so the rate holds whatever the frames do. A long frame
     * is owed three at most, as the game allows itself.
     * Held to 60 (the menu's Steady, or Auto's) every frame steps: the
     * ticks owed to the nearest whole one and never under one, so 60 frames
     * a second are a tick each whatever the jitter between them, and a
     * slower stretch gets its twos where they fall due. The game's own
     * count is vblanks, on a clock of its own beside the headset's, and
     * never under one: at the same rate the two can beat, a frame given
     * two ticks and the one after it one it was not owed. */
    if ((paced || held) && ticks) {
        double now = ts2_wall_seconds();
        if (!g_ts2_owed_on) {
            g_ts2_owed_on = 1;
            g_ts2_owed = 1.0;
            g_ts2_owed_t = now;
        }
        g_ts2_owed += (now - g_ts2_owed_t) * 60.0 * speed;
        g_ts2_owed_t = now;
        if (g_ts2_owed > 3.0)
            g_ts2_owed = 3.0;
        if (held) {
            want = (int)(g_ts2_owed + 0.5);
            /* Under one owed: a frame that only draws, when GAME SPEED is
             * slower than the game and the frame before stepped. */
            if (want < 1 && (speed >= 0.99 || g_ts2_draw_only_last))
                want = 1;
        } else {
            want = g_ts2_owed >= 1.0 ? (int)g_ts2_owed : 0;
            if (mode == 3)
                want = (g_ts2_frames_n & 1u) ? 0 : (int)ticks;      /* the test: every other frame */
            if (want < 1 && g_ts2_draw_only_last)
                want = 1;                   /* stepped early, owed back below */
        }
        g_ts2_owed -= (double)want;
        if (g_ts2_owed < -1.5)
            g_ts2_owed = -1.5;
    } else {
        g_ts2_owed_on = 0;
    }
    if (want > 0 && (uint32_t)want != ticks) {
        TS2_MEM32(k->ticks_total) += (uint32_t)want - ticks;
        TS2_MEM32(k->delta) = (uint32_t)want;
        TS2_MEM32(k->ticks) = (uint32_t)want;
        TS2_MEMF(k->delta_f) = (float)want;
        TS2_MEMF(k->ticks_f) = (float)want;
    }
    if (want == 0) {
        TS2_MEM32(k->ticks_total) -= ticks;
        TS2_MEM32(k->delta) = 0;
        TS2_MEM32(k->ticks) = 0;
        TS2_MEMF(k->delta_f) = 0.0f;
        TS2_MEMF(k->ticks_f) = 0.0f;
        g_ts2_draw_only = 1;
        g_ts2_frames_drawn_only++;
        {
            static int said;
            if (!said++)
                fprintf(stderr, "[TS2] a frame drawn without stepping the world (no vblank since "
                        "the last): the first\n");
        }
    }
    g_ts2_level_ran = 0;
    g_ts2_draw_only_last = g_ts2_draw_only;
    g_ts2_ticks_n += TS2_MEM32(k->ticks);
    if (xbox_vr_enabled())
        xbox_vr_hold_pad(g_ts2_draw_only);
    g_ts2_frames_n++;
    {
        double t = ts2_wall_seconds();
        if (g_ts2_frames_t0 <= 0.0)
            g_ts2_frames_t0 = t;
        else if (t - g_ts2_frames_t0 >= 5.0 && mode) {
            fprintf(stderr, "[TS2] %lu frames in %.1f s, %lu of them drawn without stepping the "
                    "world (%.0f steps a second, %.1f ticks a second)\n", g_ts2_frames_n,
                    t - g_ts2_frames_t0, g_ts2_frames_drawn_only,
                    (double)(g_ts2_frames_n - g_ts2_frames_drawn_only) / (t - g_ts2_frames_t0),
                    (double)g_ts2_ticks_n / (t - g_ts2_frames_t0));
            g_ts2_ticks_n = 0;
            fprintf(stderr, "[TS2]   room passes: %lu in frames stepped, %lu in frames drawn only\n",
                    g_ts2_portal_calls[0], g_ts2_portal_calls[1]);
            g_ts2_portal_calls[0] = g_ts2_portal_calls[1] = 0;
            g_ts2_frames_t0 = t;
            g_ts2_frames_n = g_ts2_frames_drawn_only = 0;
        }
    }
}

/* The level's things (each release's, in its overrides.inc): the list of
 * entities, how many, and each one's size. */
typedef struct {
    uint32_t list_at;           /* [this]: the first entity */
    uint32_t count_at;          /* [this]: how many */
    uint32_t stride;
} Ts2Entities;

/* The level's frame (input, the world's step, the cameras, the drawing).
 *
 * A frame that only draws: the draw builds an entity's matrices for a
 * camera (sub_0014DEA0) once per step, marking it done in the entity's
 * +0x38 (a bit per camera), and the step's sub_0014D0F0 is what clears
 * those bits (and the matrices' pointers, model+8..+0x14); the draw itself
 * zeroes the pointers first (sub_0014E060). With the step left out, the
 * draw found the bits set and drew every room and thing with no matrices:
 * the sky alone, flashing every other frame (seen in the headset, then on
 * the PC). So for such a frame the camera bits and the pointers
 * are cleared as the step would, and the bits put back after it, so the
 * next step copies to +0x30 what it would have. The entities the step
 * leaves alone (+0x1c's sign bit) are left alone here too. */
static int ts2_drawing_only(void);

static void ts2_drone_frame(void);         /* RECOMP_TS2_DRONE_LOG (research, below) */

static void ts2_level_frame(void (*level_frame)(void), const Ts2Entities *k)
{
    static uint16_t saved[8192];
    uint32_t list = 0;
    int n = 0, i;

    if (ts2_drawing_only() || g_ts2_draw_only) {
        list = TS2_MEM32(k->list_at);
        n = (int)TS2_MEM32(k->count_at);
        if (n < 0 || n > 8192 || !ts2_vr_ok(list, (uint32_t)n * k->stride))
            n = 0;
        for (i = 0; i < n; i++) {
            uint32_t e = list + (uint32_t)i * k->stride, m;
            saved[i] = 0;
            if ((int32_t)TS2_MEM32(e + 0x1C) < 0)
                continue;
            m = TS2_MEM32(e + 0x3C);
            if (ts2_vr_ok(m, 0x18)) {
                TS2_MEM32(m + 0x08) = 0;
                TS2_MEM32(m + 0x0C) = 0;
                TS2_MEM32(m + 0x10) = 0;
                TS2_MEM32(m + 0x14) = 0;
            }
            saved[i] = (uint16_t)TS2_MEM32(e + 0x38);
            TS2_MEM32(e + 0x38) &= ~0xFFFFu;
        }
    }
    g_ts2_in_frame = 1;
    level_frame();
    g_ts2_in_frame = 0;
    g_ts2_level_ran = 1;
    ts2_drone_frame();
    for (i = 0; i < n; i++)
        TS2_MEM32(list + (uint32_t)i * k->stride + 0x38) |= saved[i];
}

static int ts2_drawing_only(void)
{
    return g_ts2_draw_only && g_ts2_in_frame;
}

/* A part of the level's frame that steps the world (the world's own step,
 * a player's weapons, ...): not run in a frame that only draws. */
/* RECOMP_TS2_STEADY_SKIP (research): which of the parts are left out in a
 * frame that only draws, as bits (1 the world's step, 2 the players', 4
 * their weapons, 8 sub_00043F80); all of them by default. */
static int ts2_steady_skips(int which)
{
    static int mask = -1;
    if (mask < 0) {
        const char *v = getenv("RECOMP_TS2_STEADY_SKIP");
        mask = v && *v ? (int)strtol(v, NULL, 0) : 15;
    }
    return (mask & which) != 0;
}

static void ts2_world_step(void (*step)(void), int which)
{
    if (!ts2_drawing_only() || !ts2_steady_skips(which))
        step();
}

/* A player's own step (its sticks, its view, its movement): not run in a
 * frame that only draws, and the view is left as the last step made it.
 *
 * The game's camera takes its direction from the player's forward vector
 * (camera_update copies player+0x108 to camera+0x2E4), and the forward
 * vector is rebuilt from the yaw and pitch only here, in the player's step,
 * straight after view_sway. So a frame without the step is drawn through
 * the last step's camera, and the renderer has to be left believing the
 * same (the head angles it was last given, xbox_vr_head_angles): it then
 * puts each eye where the head is now, relative to that camera, and the
 * picture is right for the head as it is. Giving it the head's new angles
 * here (as this once did) told it the game's camera had turned
 * when it had not: on every such frame the world, and the gun, jumped by
 * however far the head had turned since the step -- the head-tracking
 * judder seen in the headset. */
static void ts2_vr_phone_test(void);
static void ts2_vr_remote_test(void);
static void ts2_vr_cam_test(void);

static float g_ts2_play_move_now = 1.0f;     /* MOVE SPEED, while player 1's update runs */

static void ts2_player_step(void (*player_update)(void))
{
    if (!ts2_drawing_only() || !ts2_steady_skips(2)) {
        uint32_t p = ts2_vr_current();
        float k = ts2_play(TS2_PLAY_MOVE);

        if (k != 1.0f && p && p == ts2_vr_player() && ts2_play_solo() && ts2_vr_ok(p, 0xC8)) {
            /* The stance's speed scaled for the update, then put back
             * (unless the update set it anew). A frame's step is at most
             * the console's largest: 3 ticks at 6.25 a second. */
            float t = k_ts2_vr.ticks ? TS2_MEMF(k_ts2_vr.ticks) : 1.0f, c0, c4;
            if (t > 0.0f && k * t > 3.0f)
                k = 3.0f / t;
            if (k > 1.5f)
                k = 1.5f;
            c0 = TS2_MEMF(p + 0xC0);
            c4 = TS2_MEMF(p + 0xC4);
            TS2_MEMF(p + 0xC0) = c0 * k;
            TS2_MEMF(p + 0xC4) = c4 * k;
            g_ts2_play_move_now = k;
            player_update();
            g_ts2_play_move_now = 1.0f;
            if (TS2_MEMF(p + 0xC0) == c0 * k)
                TS2_MEMF(p + 0xC0) = c0;
            if (TS2_MEMF(p + 0xC4) == c4 * k)
                TS2_MEMF(p + 0xC4) = c4;
        } else {
            player_update();
        }
    }
    ts2_vr_phone_test();
    ts2_vr_remote_test();
    ts2_vr_cam_test();
}

/* ── VR: what each hand feels ─────────────────────────────────────────────
 *
 * Weapon-specific haptics. TimeSplitters 2 rumbles its pad
 * from its own data, by hand: fire (USA sub_000B0670) sets the hand's
 * rumble, hand+0xD4, from the fire mode's +0x6C (a pistol 0.3, the
 * shotguns 1.0), and the hand's fire frame decays it each tick by the fire
 * mode's +0x70 x 0.9 (weapon 15 also ramps it up while held); a hit sets
 * player+0x8F4 by the damage's kind (and a landing too); arms+0xF4 is a
 * third. On the console all go to one pad's two motors, and only with the
 * profile's vibration on; spread onto the Touch controllers that put each
 * gun's rumble on both hands and the hits on the gun hand. In VR the title
 * says what each hand feels (xbox_vr_set_title_haptics):
 *   - a shot: a short pulse on the hand that fired, shaped by its kind
 *     (k_ts2_hap: a pistol's tap, a shotgun's thump, a launcher's low whump)
 *     and scaled by the game's own +0x6C (none where that is 0);
 *   - the game's rumble of that hand, as a held level while the game is
 *     still moving it (its frame stops in a switch or the pause; a value
 *     left standing is not played);
 *   - a hit, the game's +0x8F4, on both hands, the nearer harder (the hit's
 *     push, msg+0x2C, against the view's left, player+0x130), and arms+0xF4;
 *   - a clip seated (the hand's own reload, k_ts2_vr_haptics), and a punch
 *     landing, on that hand.
 * The VR menu's HAPTICS scales it all. The main gun is the right hand's,
 * as it is drawn (left-handed too). */
enum { TS2H_NONE, TS2H_PISTOL, TS2H_MAGNUM, TS2H_RIFLE, TS2H_AUTO, TS2H_HEAVY, TS2H_SHOTGUN,
       TS2H_SNIPER, TS2H_LAUNCHER, TS2H_THROWN, TS2H_ENERGY, TS2H_FLAME, TS2H_CLASSES };
static const struct { float onset, sec, freq, sustain, reload; } k_ts2_hap[TS2H_CLASSES] = {
    /* onset  sec     Hz     held  reload */
    { 0.00f, 0.000f,   0.0f, 0.0f, 0.00f },     /* NONE: the camera, the Uplink, Unarmed */
    { 0.55f, 0.018f, 250.0f, 1.0f, 0.40f },     /* PISTOL */
    { 0.85f, 0.030f, 160.0f, 1.0f, 0.50f },     /* MAGNUM: the revolver */
    { 0.70f, 0.025f, 180.0f, 1.0f, 0.50f },     /* RIFLE */
    { 0.50f, 0.014f, 220.0f, 1.0f, 0.45f },     /* AUTO: the S47, Tommy Gun, SBP90 */
    { 0.40f, 0.012f, 120.0f, 0.8f, 0.50f },     /* HEAVY: the Minigun */
    { 1.00f, 0.045f,  90.0f, 1.0f, 0.55f },     /* SHOTGUN */
    { 1.00f, 0.035f, 140.0f, 1.0f, 0.50f },     /* SNIPER: the sniper and vintage rifles */
    { 0.90f, 0.060f,  70.0f, 1.2f, 0.55f },     /* LAUNCHER */
    { 0.25f, 0.015f, 200.0f, 0.0f, 0.30f },     /* THROWN */
    { 0.45f, 0.030f, 300.0f, 1.0f, 0.45f },     /* ENERGY: the laser, plasma, sci-fi guns */
    { 0.30f, 0.020f, 110.0f, 0.7f, 0.40f },     /* FLAME: the flamethrower, the extinguisher */
};
/* By weapon id (USA, from RECOMP_TS2_SLOT_NAMES=1); -1: by its data. */
static const signed char k_ts2_hap_weapon[46] = {
    TS2H_PISTOL, TS2H_PISTOL, TS2H_PISTOL, TS2H_MAGNUM,             /* 0-3 silenced pistol, -luger, luger, revolver */
    TS2H_SHOTGUN, TS2H_HEAVY, TS2H_SNIPER, TS2H_SNIPER,             /* 4-7 12-gauge, minigun, sniper, vintage */
    TS2H_FLAME, TS2H_FLAME, TS2H_AUTO, TS2H_ENERGY,                 /* 8-11 flamethrower, extinguisher, S47, ElectroTool */
    TS2H_ENERGY, TS2H_LAUNCHER, TS2H_LAUNCHER, TS2H_ENERGY,         /* 12-15 sci-fi handgun, rocket, homing, lasergun */
    TS2H_ENERGY, TS2H_LAUNCHER, -1, TS2H_THROWN,                    /* 16-19 plasma autorifle, grenade l., -, prox mine */
    TS2H_THROWN, TS2H_THROWN, TS2H_THROWN, TS2H_AUTO,               /* 20-23 remote, timed mine, TNT, Tommy Gun */
    TS2H_AUTO, TS2H_SHOTGUN, TS2H_THROWN, -1,                       /* 24-27 SBP90, shotgun, brick, - */
    -1, -1, -1, -1, -1, -1,                                         /* 28-33 */
    TS2H_NONE, TS2H_NONE, TS2H_RIFLE, TS2H_THROWN,                  /* 34-37 camera, Uplink, crossbow, gun powder */
    -1, -1, TS2H_ENERGY, -1, -1, -1, -1, TS2H_NONE                  /* 38-45 ..., 40 sci-fi handgun, 45 unarmed */
};
static double g_ts2_hap_fired[2];       /* VR hand: when it last fired */
static float  g_ts2_hit_side;           /* the last hit on player 1: +1 from the left, -1 the right */
static double g_ts2_hit_t = -10.0;      /* when */

static int ts2_vr_hand_weapon(uint32_t player, int h);
static int ts2_vr_punch_hand_now(void);

/* RECOMP_TS2_VR_HAPTIC_TEST=1 (research): the same without a headset, each
 * pulse and each level's change logged ("[TS2-VR] haptic"). */
static int ts2_hap_test(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("RECOMP_TS2_VR_HAPTIC_TEST");
        on = v && *v && strcmp(v, "0") != 0;
    }
    return on;
}

static int ts2_hap_on(void) { return xbox_vr_active() || ts2_hap_test(); }

static void ts2_hap_pulse(int vh, float amp, float sec, float freq, const char *why)
{
    xbox_vr_haptic(vh, amp, sec, freq);
    if (ts2_hap_test())
        fprintf(stderr, "[TS2-VR] %.3f haptic %s: %s hand %.2f for %.0f ms at %.0f Hz\n", ts2_vr_seconds(),
                why, vh == XBOX_VR_HAND_RIGHT ? "right" : "left", (double)amp, sec * 1000.0, (double)freq);
}

static void ts2_hap_level(int vh, int ch, float lvl, float freq)
{
    static float was[2][XBOX_VR_HAPTIC_LEVELS];
    xbox_vr_haptic_level(vh, ch, lvl, freq);
    if (ts2_hap_test() && fabsf(lvl - was[vh][ch]) > 0.1f) {
        static const char *const names[XBOX_VR_HAPTIC_LEVELS] = { "gun", "hit", "body" };
        fprintf(stderr, "[TS2-VR] %.3f haptic level %s, %s hand: %.2f\n", ts2_vr_seconds(), names[ch],
                vh == XBOX_VR_HAND_RIGHT ? "right" : "left", (double)lvl);
        was[vh][ch] = lvl;
    }
}

/* A fire mode's record: weapons + 0x240 x weapon + 0x60 + 0xB0 x mode. */
static uint32_t ts2_hap_mode(int weapon, uint32_t mode)
{
    uint32_t fm;
    if (!k_ts2_vr.weapons || weapon < 0 || weapon >= 64 || mode > 1)
        return 0;
    fm = k_ts2_vr.weapons + 0x240u * (uint32_t)weapon + 0x60u + 0xB0u * mode;
    return ts2_vr_ok(fm, 0x74) ? fm : 0;
}

static int ts2_hap_class(int weapon, uint32_t fm)
{
    int c = weapon >= 0 && weapon < 46 ? k_ts2_hap_weapon[weapon] : -1;
    if (c >= 0)
        return c;
    if (fm) {
        float r = TS2_MEMF(fm + 0x6C);
        if (TS2_MEM32(fm + 8) > 1u && (TS2_MEM32(fm) & 2u))
            return TS2H_SHOTGUN;                /* pellets, and their own spread */
        if (r > 0.0f && r <= 0.1f)
            return TS2H_THROWN;
    }
    return weapon < 0 ? TS2H_NONE : TS2H_RIFLE;
}

/* A shot from player 1's hand record (after fire set its rumble). */
static void ts2_hap_shot(uint32_t player, uint32_t hand, uint32_t gun)
{
    int vh = hand == player + TS2P_HAND1 ? XBOX_VR_HAND_RIGHT : XBOX_VR_HAND_LEFT;
    int w = ts2_vr_ok(gun, 0x40) ? (int)TS2_MEM32(gun + TS2G_WEAPON) : -1;
    uint32_t fm = ts2_hap_mode(w, TS2_MEM32(hand + 0x48));
    float r = TS2_MEMF(hand + 0xD4), amp;
    int c = ts2_hap_class(w, fm);

    g_ts2_hap_fired[vh] = ts2_vr_seconds();
    if (!(r > 0.0f && r < 4.0f) || c == TS2H_NONE)
        return;                                 /* the game gives it none */
    amp = k_ts2_hap[c].onset * r / 0.6f;
    ts2_hap_pulse(vh, amp > 1.0f ? 1.0f : amp, k_ts2_hap[c].sec, k_ts2_hap[c].freq, "shot");
}

/* A damage message (deal_damage, ts2_play_damage) as it is dealt: which
 * side a hit on player 1 came from, and a punch of theirs landing. */
static void ts2_hap_damage(uint32_t msg)
{
    uint32_t player = ts2_vr_player(), me, target, att, resp, arms;

    if (!ts2_hap_on() || !player || !ts2_vr_ok(msg, 0x30) || !ts2_vr_ok(player, 0x1C0))
        return;
    me = TS2_MEM32(player + 0x1BC);
    target = TS2_MEM32(msg);
    att = TS2_MEM32(msg + 4);
    resp = TS2_MEM32(msg + 8);
    if (!me)
        return;
    if (target == me) {
        /* msg+0x2C: the push's direction (away from where it came from),
         * there when msg+0x20 (where it hit) is not -1. */
        uint32_t dp = TS2_MEM32(msg + 0x2C);
        float side = 0.0f;
        if ((int32_t)TS2_MEM32(msg + 0x20) != -1 && ts2_vr_ok(dp, 12) && ts2_vr_ok(player, 0x13C)) {
            float d[3], l[3], dl, ll, dot;
            int k;
            for (k = 0; k < 3; k++) {
                d[k] = TS2_MEMF(dp + 4u * (uint32_t)k);
                l[k] = TS2_MEMF(player + 0x130u + 4u * (uint32_t)k);
            }
            dl = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            ll = sqrtf(l[0] * l[0] + l[1] * l[1] + l[2] * l[2]);
            dot = d[0] * l[0] + d[1] * l[1] + d[2] * l[2];
            if (dl > 1e-4f && ll > 1e-4f && dl == dl && ll == ll)
                side = -dot / (dl * ll);
        }
        g_ts2_hit_side = side > 1.0f ? 1.0f : side < -1.0f ? -1.0f : side;
        g_ts2_hit_t = ts2_vr_seconds();
        if (ts2_hap_test())
            fprintf(stderr, "[TS2-VR] %.3f haptic: hit on player 1, kind %d, amount %.2f, from the %s (%.2f)\n",
                    g_ts2_hit_t, (int)TS2_MEM32(msg + 0x18), (double)TS2_MEMF(msg + 0x1C),
                    side > 0.2f ? "left" : side < -0.2f ? "right" : "front or back", (double)side);
    } else if ((att == me || resp == me) && (arms = ts2_vr_arms(player)) != 0 &&
               TS2_MEM32(arms + TS2A_SLOT_HELD) == 0) {
        /* Unarmed: a punch of theirs landing, on the hand that threw it --
         * only while the fists' instance plays the punch (0xA9): not a mine
         * or a grenade of theirs going off (msg+8 credits those too). */
        uint32_t fo = TS2_MEM32(player + TS2P_HAND1 + 0x44);
        uint32_t inst = ts2_vr_ok(fo, 0x40) ? TS2_MEM32(fo + 0x3C) : 0;
        int h = ts2_vr_punch_hand_now();
        static double last;
        double t = ts2_vr_seconds();
        if (!ts2_vr_ok(inst, 0xE0) ||
            (TS2_MEM32(inst + 0x98) != 0xA9u && TS2_MEM32(inst + 0xDC) != 0xA9u))
            return;
        if (t - last > 0.15) {
            last = t;
            ts2_hap_pulse(h >= 0 ? h : XBOX_VR_HAND_RIGHT, 0.9f, 0.05f, 80.0f, "punch landed");
        }
    }
}

/* Each presented frame: the game's own rumble of each hand, of hits, of the
 * arms, as held levels -- while the game moves them (on a stepped frame;
 * paused or a frame only drawn, nothing new, and the last lapses). */
static void ts2_vr_haptics(uint32_t player)
{
    static float last_hand[2], last_hit, last_body, episode_side;
    double t = ts2_vr_seconds();
    uint32_t arms;
    float hit, body;
    int h;

    if (!player || !ts2_vr_ok(player, 0x900) || g_ts2_draw_only ||
        (k_ts2_vr.ticks && TS2_MEMF(k_ts2_vr.ticks) == 0.0f))
        return;
    for (h = 0; h < 2; h++) {
        uint32_t rec = player + (h ? TS2P_HAND1 : TS2P_HAND0);
        int vh = h ? XBOX_VR_HAND_RIGHT : XBOX_VR_HAND_LEFT;
        int w = ts2_vr_hand_weapon(player, h);
        int c = ts2_hap_class(w, ts2_hap_mode(w, TS2_MEM32(rec + 0x48)));
        float v = TS2_MEMF(rec + 0xD4), lvl = 0.0f;
        int moving = v != last_hand[h] || t - g_ts2_hap_fired[vh] < 0.2;
        last_hand[h] = v;
        if (moving && v > 0.1f && v < 4.0f)
            lvl = v * k_ts2_hap[c].sustain;
        ts2_hap_level(vh, XBOX_VR_HAPTIC_GUN, lvl, k_ts2_hap[c].freq);
    }
    hit = TS2_MEMF(player + 0x8F4);
    if (!(hit > 0.1f && hit < 8.0f) || hit == last_hit) {
        if (!(hit > 0.1f && hit < 8.0f))
            episode_side = 0.0f;
        ts2_hap_level(XBOX_VR_HAND_LEFT, XBOX_VR_HAPTIC_HIT, 0.0f, 0.0f);
        ts2_hap_level(XBOX_VR_HAND_RIGHT, XBOX_VR_HAPTIC_HIT, 0.0f, 0.0f);
    } else {
        float far, k = hit > 1.0f ? 1.0f : hit;
        if (hit > last_hit + 0.05f)             /* a new one: a hit's side, or a landing's none */
            episode_side = t - g_ts2_hit_t < 0.3 ? g_ts2_hit_side : 0.0f;
        far = 1.0f - 0.65f * fabsf(episode_side);
        far = far < 0.35f ? 0.35f : far;
        ts2_hap_level(XBOX_VR_HAND_LEFT, XBOX_VR_HAPTIC_HIT, episode_side >= 0.0f ? k : k * far, 0.0f);
        ts2_hap_level(XBOX_VR_HAND_RIGHT, XBOX_VR_HAPTIC_HIT, episode_side <= 0.0f ? k : k * far, 0.0f);
    }
    last_hit = hit;
    arms = ts2_vr_arms(player);
    body = arms && ts2_vr_ok(arms, 0xF8) ? TS2_MEMF(arms + 0xF4) : 0.0f;
    if (body > 0.1f && body < 4.0f && body != last_body) {
        ts2_hap_level(XBOX_VR_HAND_LEFT, XBOX_VR_HAPTIC_BODY, body > 1.0f ? 1.0f : body, 0.0f);
        ts2_hap_level(XBOX_VR_HAND_RIGHT, XBOX_VR_HAPTIC_BODY, body > 1.0f ? 1.0f : body, 0.0f);
    }
    last_body = body;
}

/* ── Gameplay's hooks (see "Gameplay" above) ── */

/* deal_damage(msg): msg +0 target, +4 attacker, +8 the player responsible,
 * +0x1C the amount (float). Character +0x19C health, +0x1A0 its most;
 * arms (+0x124) +0x10 armour. */
static void ts2_play_damage(void (*deal)(void))
{
    uint32_t msg = TS2_MEM32(g_esp + 4), player = ts2_vr_player();
    float taken = ts2_play(TS2_PLAY_TAKEN), dealt = ts2_play(TS2_PLAY_DEALT);

    ts2_hap_damage(msg);

    if ((taken != 1.0f || dealt != 1.0f) && player && ts2_play_solo() && ts2_vr_ok(msg, 0x20)) {
        uint32_t me = TS2_MEM32(player + 0x1BC), target = TS2_MEM32(msg);
        uint32_t att = TS2_MEM32(msg + 4), resp = TS2_MEM32(msg + 8);
        float amt = TS2_MEMF(msg + 0x1C);

        if (me && target == me && taken != 1.0f && amt > 0.0f && ts2_vr_ok(me, 0x1A4)) {
            uint32_t arms = TS2_MEM32(me + 0x124);
            float most = TS2_MEMF(me + 0x1A0), armour = ts2_vr_ok(arms, 0x14) ? TS2_MEMF(arms + 0x10) : 0.0f;
            if (!(armour == armour) || armour < 0.0f || armour > 1e6f)
                armour = 0.0f;
            if ((att || resp) && amt < most + armour) {
                amt *= taken;
                TS2_MEMF(msg + 0x1C) = amt < 0.01f ? 0.01f : amt;
            }
        } else if (me && target != me && (att == me || resp == me) && dealt != 1.0f && amt > 0.0f &&
                   ts2_vr_ok(target, 0x130) && TS2_MEM32(target + 0xC) == 8 &&
                   TS2_MEM32(target + 0x128) == 0) {
            uint32_t ta = TS2_MEM32(target + 0x124);
            if (!(ts2_vr_ok(ta, 0xC) && TS2_MEM32(ta + 8) == 1))
                TS2_MEMF(msg + 0x1C) = amt * dealt;
        }
    }
    deal();
}

/* The player's ammo used, sub_000B0540(arms, gun, hand, type, count,
 * clip): a clip of 0 or 1 fires from what is carried. What it was is put
 * back after (the game may itself not take any: its own endless ammo). */
static void ts2_play_ammo_use(void (*use)(void))
{
    uint32_t arms = TS2_MEM32(g_esp + 4), gun = TS2_MEM32(g_esp + 8), type = TS2_MEM32(g_esp + 0x10);
    int clip = (int)TS2_MEM32(g_esp + 0x18), mode = (int)(ts2_play(TS2_PLAY_AMMO) + 0.5f);
    uint32_t player = ts2_vr_player(), pool;
    uint32_t before;

    if (!mode || !player || arms != ts2_vr_arms(player) || !ts2_play_solo() || type == 0 || type >= 28 ||
        !ts2_vr_ok(arms, 0xAA0) || !ts2_vr_ok(gun, 0xA0)) {
        use();
        return;
    }
    pool = clip > 1 ? gun + 0x34u + 4u * type : arms + 0xA2Cu + 4u * type;
    before = TS2_MEM32(pool);
    if (clip <= 1) {
        /* Raised by the shot first: a weapon that fires from what it
         * carries is put away inside the call when that reaches 0
         * (weapon 15), before it could be put back. */
        int count = (int)TS2_MEM32(g_esp + 0x14);
        if (count > 0)
            TS2_MEM32(pool) = before + (uint32_t)count;
    }
    use();
    if (mode == 1 || clip <= 1)
        TS2_MEM32(pool) = before;
}

static void ts2_play_reload_endless(void (*reload)(void));

/* A reload, sub_000AB9F0 (eax the gun, [esp+4] the arms, [esp+8] the hand
 * when the hand's own reload calls it, k_ts2_vr_haptics): a pulse on that
 * hand when its clip rose. */
static void ts2_play_reload(void (*reload)(void))
{
    uint32_t gun = g_eax, arms = TS2_MEM32(g_esp + 4), hrec = TS2_MEM32(g_esp + 8);
    uint32_t player = ts2_vr_player(), clip = 0, before = 0;
    int vh = -1, w = -1;

    /* [esp+0x18]: sub_000ACA70's own return (its three pushes, its two
     * arguments, the call): from the weapon switch it is no reload. */
    if (ts2_hap_on() && player && k_ts2_vr_haptics[0] && TS2_MEM32(g_esp) == k_ts2_vr_haptics[0] &&
        TS2_MEM32(g_esp + 0x18) != k_ts2_vr_haptics[1] &&
        arms == ts2_vr_arms(player) && ts2_vr_ok(gun, 0x40) && k_ts2_vr.weapons) {
        vh = hrec == player + TS2P_HAND1 ? XBOX_VR_HAND_RIGHT : hrec == player + TS2P_HAND0 ? XBOX_VR_HAND_LEFT : -1;
        w = (int)TS2_MEM32(gun + TS2G_WEAPON);
        if (vh >= 0 && w >= 0 && w < 64) {
            uint32_t type = TS2_MEM32(k_ts2_vr.weapons + 0x240u * (uint32_t)w + 0x10u);
            if (type && type < 28) {
                clip = gun + 0x34u + 4u * type;
                before = TS2_MEM32(clip);
            }
        }
    }
    ts2_play_reload_endless(reload);
    if (clip && TS2_MEM32(clip) > before) {
        int c = ts2_hap_class(w, 0);
        ts2_hap_pulse(vh, k_ts2_hap[c].reload > 0.0f ? k_ts2_hap[c].reload : 0.4f, 0.03f, 160.0f, "clip seated");
    }
}

/* With Endless, what is carried of both the gun's kinds of ammo is put back
 * after a reload. */
static void ts2_play_reload_endless(void (*reload)(void))
{
    uint32_t gun = g_eax, arms = TS2_MEM32(g_esp + 4), player = ts2_vr_player();
    uint32_t t[2] = { 0, 0 }, keep[2] = { 0, 0 };
    int k, w;

    if ((int)(ts2_play(TS2_PLAY_AMMO) + 0.5f) != 2 || !player || arms != ts2_vr_arms(player) ||
        !ts2_play_solo() || !ts2_vr_ok(gun, 0x40) || !ts2_vr_ok(arms, 0xAA0) || !k_ts2_vr.weapons) {
        reload();
        return;
    }
    w = (int)TS2_MEM32(gun + TS2G_WEAPON);
    for (k = 0; w >= 0 && w < 64 && k < 2; k++) {
        t[k] = TS2_MEM32(k_ts2_vr.weapons + 0x240u * (uint32_t)w + (k ? 0x18u : 0x10u));
        if (t[k] && t[k] < 28)
            keep[k] = TS2_MEM32(arms + 0xA2Cu + 4u * t[k]);
    }
    reload();
    for (k = 0; k < 2; k++)
        if (t[k] && t[k] < 28)
            TS2_MEM32(arms + 0xA2Cu + 4u * t[k]) = keep[k];
}

static void ts2_mm_dump(void)
{
    /* RECOMP_TS2_MM_DUMP=<file> (research, USA): once MapMaker has built
         * its tile definitions (the base one of each of the 30 tile types at
         * [0x49A460 + 4 x type], the next rotation's at its +0x94), every
         * type's four as raw 0x98-byte records, to learn how a rotation
         * turns a tile's cells and doorways. */
        static int done;
        const char *path = done ? NULL : getenv("RECOMP_TS2_MM_DUMP");
        if (path && *path && TS2_MEM32(0x0049A460u) && ts2_vr_ok(TS2_MEM32(0x0049A460u), 0x98)) {
            FILE *f = fopen(path, "wb");
            uint32_t t, r;
            done = 1;
            for (t = 0; f && t < 30; t++) {
                uint32_t def = TS2_MEM32(0x0049A460u + 4u * t);
                for (r = 0; r < 4; r++) {
                    uint8_t rec[0x98];
                    uint32_t k;
                    for (k = 0; k < 0x98; k++)
                        rec[k] = ts2_vr_ok(def, 0x98) ? *(volatile uint8_t *)((uintptr_t)(def + k) + g_xbox_mem_offset) : 0;
                    fwrite(&def, 4, 1, f);
                    fwrite(rec, 1, 0x98, f);
                    def = ts2_vr_ok(def, 0x98) ? TS2_MEM32(def + 0x94) : 0;
                }
            }
            if (f)
                fclose(f);
            fprintf(stderr, "[TS2] MapMaker tile definitions written to %s\n", path);
        }
}

/* ── The Story randomizer ─────────────────────────────────────────────────
 *
 * A Story randomizer on a VR menu tab of its own; Story only; enemies,
 * pickups and starting weapons shuffled; never the bosses, the characters
 * a mission needs, or mission items. Stage 1: everything is drawn from
 * what the level itself loads, so nothing is asked for that its pak does
 * not carry.
 *
 * How a story level is described (docs/vr/ts2-game-hooks.md, section 10):
 * the level table (0x20 each: +4 the level, +0x10 its story descriptor)
 * gives a descriptor in writable .data whose +4 is the weapon set's index
 * (sets: +4 the count, +8 the slots), +8 the character list's record
 * (+0 the count, +4 (chr, ?) pairs of int16), +0x14/+0x18 the pickups
 * (0x20 each: +0 filters, +4 type, +8 index, +0x10 ammo, +0x18 pad) and
 * +0x44/+0x48 the spawners (0x50 each: +0 role, +0xC the character's
 * index in the list, +0x10 the gun's in the set (-1 unarmed), +0x28
 * flags, +0x2C most alive, +0x30 how many, +0x34 seconds between). The
 * level loads its set's guns and its list's characters at level load
 * (sub_000DD430 USA, at each start and restart), creates the pickups from
 * the records and spawns from the spawners as it plays. So at level load,
 * before the game reads any of it, the records are put back as the disc
 * has them and then, with the randomizer on, changed:
 *
 *   WEAPONS     the guns lying in the level (weapon pickups whose slot is a
 *               gun: not the Temporal Uplink, tools, mines, TNT) trade
 *               places with each other, each keeping its own ammo row --
 *               the player's first guns, pickups by the start, included
 *   PICKUP SPOTS  guns, ammo, health and armour trade their pads (not the
 *               start's own, flag 0x800, nor those for a player count)
 *   ENEMIES     an armed spawner with no role gets another of the level's
 *               own armed enemy characters
 *   ENEMY GUNS  ... and another of the set's guns that enemies carry
 *   ENEMY NUMBERS  Fewer: some lone guards not there, waves one fewer at
 *               a time and slower; More: some lone guards with a second
 *               coming later out of sight, waves one more and faster
 *   TOUGHNESS   Mixed: each spawner's enemies tougher or weaker (health,
 *               and in step their reaction and aim), from 0.66x to 1.5x
 *   WEAPON SET  (stage 2)
 *               the level's own set, or one of the Arcade's named sets
 *               (Assorted, Plasma, Conventional, Explosives, Firestarter,
 *               Retro, Neon, Rockets, MapMaker; or one at random): each gun
 *               of the level's set becomes one of that set's, a pistol for
 *               a pistol, a rifle for a rifle where it has one, and one
 *               enemies carry if enemies carry it. The Uplink, tools and
 *               mines stay. A story level opens only its own pak, which
 *               has only its own guns, so with a set chosen the shared
 *               gun.pak and sounds.pak are opened behind it, as an Arcade
 *               level opens them (the mounts, sub_00086560 USA, wrapped):
 *               the level's own files still win, the new guns' come from
 *               there. Done first, so the shuffles work on the new set.
 *               Also the player's own custom sets: the five an Arcade
 *               game's CUSTOM weapon set edits, kept in the
 *               profile (its record at [0x493144] + 0x20D8 x [0x3F4E90],
 *               +0xE0 the Arcade block, +0xF8 + 0x44 x k each set: +4 the
 *               count, +8 the slots, -1 a place not set; all -1 when the
 *               profile is made, sub_00090270). CUSTOM 1-5 by name, and in
 *               RANDOM's choice when not blank (a set with no gun is).
 *               EACH TIME: as RANDOM, but drawn afresh at every level start,
 *               a restart too, whatever the seed.
 *   ENEMIES     ANY LEVEL (so Chicago's goons can turn up on Planet X): four
 *               of the other story levels' ordinary armed enemies (the same
 *               test as above, over every story descriptor: 29 characters,
 *               all in chr.pak) join the level's character list, which the
 *               level loads at level load, and the shuffle draws from both;
 *               the shared chr.pak and sounds.pak are opened behind the
 *               level's pak, as an Arcade level opens them, for their models
 *               and voices.
 *
 * Never changed: a spawner with a role (level code knows its characters
 * by it: bosses, Big Tony, Khallos, kill counts), the special characters
 * (the undead and zombies, the Splitters, robots, the monkey, Nikolai and
 * the like: generic code tests their numbers), Siberia's Hybrid Mutants
 * (an objective counts them by character), mission items, keys. Each
 * level's changes follow from the seed and the level alone, so a retry
 * is the same. Applies from the next level start.
 *
 * RECOMP_TS2_RANDO=<seed>: on, with that seed, over the menu. */
typedef struct {
    uint32_t level_table;       /* 0x20 each: +4 the level, +0x10 the story descriptor */
    uint32_t level;             /* the level number's global */
    uint32_t mode;              /* the game mode's global: 4 Story */
    uint32_t weapon_sets;       /* 0x44 each */
    uint32_t char_lists;        /* 0x7C each */
    uint32_t named_sets;        /* the first of the Arcade's nine named sets */
    void   (*mount)(void);      /* (path, 0, 1): one more pak opened */
    uint32_t gun_pak, sounds_pak;   /* their paths' text, in the XBE */
    uint32_t chr_pak;
    uint32_t profiles, profile_at;  /* -> the profiles' records; which is in use */
    uint32_t profile_size;          /* each record's size */
    uint32_t custom_sets;           /* the first custom set, from a record's start */
    uint32_t ncustom;               /* how many */
} Ts2Rando;
extern const Ts2Rando k_ts2_rando;
/* SUPPLIES and MUSIC (the Randomizer page): the Story levels' music rows
 * (13 track ids a level-table index, read when the level opens its music:
 * 1 the main track, 2 a second or boss one, 4-6 cutscene or special tracks
 * or copies of the main one), the ammo amount table a gun's or an ammo
 * pickup's record names by row (+0x10: 70 rows of the rounds for Easy,
 * Normal and Hard, a pair each for the item's two kinds of ammo; -1 the
 * gun's own), and the armour pickups' share of the most armour (a float an
 * armour's idx, +8: even half, odd full). 0: not found in this release. */
typedef struct {
    uint32_t music_rows;
    uint32_t amounts;
    uint32_t armour;
} Ts2RandoSupplies;
extern const Ts2RandoSupplies k_ts2_rando_supplies;

/* ── ROOM ECHO: an echo for each level (xbox_DSoundSetRoom) ────────────
 *
 * TimeSplitters 2 sets every level's room to none (I3DL2 room -10000: the
 * headset's log), so its sound is dry everywhere, as it was on the
 * console; every 3D voice still sends to the room (the XDK's default mix
 * bins). Here (stages 1 and 2 of the 3D sound) each level is given the
 * echo of its kind of place, heard while ROOM ECHO (the VR menu's GENERAL
 * page) is on.
 *
 * The rooms are the standard I3DL2 presets (DirectSound's
 * I3DL2_ENVIRONMENT_PRESET_*, as Wine's dsound.h has them), TS2_ROOM_QUIETER
 * hundredths of a dB quieter and their tails cut to TS2_ROOM_LONGEST
 * seconds: every shot and step goes into them. Which level is which: the
 * level table (USA 0x2D0F48; +0 a name's text id, +4 the number), its names
 * read from the English text (USA 0x335EC0); the kind of place from the
 * levels themselves. To be tuned by ear in the headset. */
#define TS2_ROOM_QUIETER (-400)
#define TS2_ROOM_LONGEST 3.0f

typedef struct {
    const char *name;
    XboxDSoundRoom room;
} Ts2Room;
/* room, room HF, rolloff, decay s, decay HF, reflections, delay s, reverb, delay s,
 * diffusion, density, HF reference */
static const Ts2Room k_ts2_rooms[] = {
    { "open air",       { -1000, -270, 0.0f, 1.49f, 0.86f, -1204, 0.007f, -4, 0.011f, 100.0f, 100.0f, 5000.0f } },   /* ALLEY */
    { "room",           { -1000, -600, 0.0f, 1.30f, 0.83f, -1000, 0.010f, -200, 0.020f, 100.0f, 100.0f, 5000.0f } }, /* MEDIUMROOM */
    { "large room",     { -1000, -600, 0.0f, 1.50f, 0.83f, -1600, 0.020f, -1000, 0.040f, 100.0f, 100.0f, 5000.0f } }, /* LARGEROOM */
    { "hall",           { -1000, -600, 0.0f, 1.80f, 0.70f, -1300, 0.015f, -800, 0.030f, 100.0f, 100.0f, 5000.0f } }, /* MEDIUMHALL */
    { "corridors",      { -1000, -300, 0.0f, 1.49f, 0.59f, -1219, 0.007f, 441, 0.011f, 100.0f, 100.0f, 5000.0f } },  /* HALLWAY */
    { "stone",          { -1000, -300, 0.0f, 2.31f, 0.64f, -711, 0.012f, 83, 0.017f, 100.0f, 100.0f, 5000.0f } },    /* STONEROOM */
    { "stone corridors",{ -1000, -237, 0.0f, 2.70f, 0.79f, -1214, 0.013f, 395, 0.020f, 100.0f, 100.0f, 5000.0f } }, /* STONECORRIDOR */
    { "hangar",         { -1000, -1000, 0.0f, 10.05f, 0.23f, -602, 0.020f, 198, 0.030f, 100.0f, 100.0f, 5000.0f } }, /* HANGAR */
    { "big top",        { -1000, -476, 0.0f, 4.32f, 0.59f, -789, 0.020f, -289, 0.030f, 100.0f, 100.0f, 5000.0f } },  /* AUDITORIUM */
    { "cave",           { -1000, 0, 0.0f, 2.91f, 1.30f, -602, 0.015f, -302, 0.022f, 100.0f, 100.0f, 5000.0f } },      /* CAVE */
};
enum { R_OPEN, R_ROOM, R_LARGE, R_HALL, R_CORRIDORS, R_STONE, R_STONE_CORRIDORS, R_HANGAR,
       R_BIG_TOP, R_CAVE, R_NONE = -1 };

/* Level number -> room. The names are the game's own (the Arcade's); the
 * story levels are noted. Not listed (the front end, MapMaker's editor,
 * loading, the credits, the intro): no room. */
static const struct { uint32_t level; int room; } k_ts2_level_rooms[] = {
    { 10, R_OPEN },             /* Compound */
    { 11, R_OPEN },             /* Streets */
    { 13, R_OPEN },             /* Site */
    { 20, R_LARGE },            /* Warehouse: Chicago, 1932 */
    { 21, R_ROOM },             /* Chinese */
    { 29, R_STONE },            /* Pyramid (Arcade) */
    { 31, R_HANGAR },           /* Atom Smasher, 1972 */
    { 32, R_OPEN },             /* Wild West, 1853 */
    { 33, R_HANGAR },           /* Hangar */
    { 34, R_STONE_CORRIDORS },  /* Notre Dame, 1895 */
    { 35, R_LARGE },            /* Dam: Siberia, 1990 */
    { 36, R_LARGE },            /* Ice Station */
    { 38, R_OPEN },             /* NeoTokyo, 2280 */
    { 39, R_CORRIDORS },        /* Spacestation, 2019 */
    { 40, R_HALL },             /* Planet X, 2401 */
    { 41, R_HANGAR },           /* Robot Factory, 2315 */
    { 42, R_STONE },            /* Mexican Mission */
    { 43, R_ROOM },             /* Nightclub */
    { 45, R_CORRIDORS },        /* Hospital */
    { 46, R_OPEN },             /* Scrapyard */
    { 47, R_BIG_TOP },          /* Circus */
    { 48, R_STONE },            /* Pyramid: Aztec Ruins, 1920 */
    { 50, R_HALL },             /* Ufopia */
    { 55, R_OPEN },             /* Training Ground */
    { 56, R_CAVE },             /* Chasm */
    { 64, R_HANGAR },           /* Robot Factory (Arcade) */
    { 65, R_OPEN },             /* Scrapyard (Arcade) */
    { 100, R_ROOM },            /* MapMaker's maps */
};

/* Once a frame (ts2_present): the level's room when the level changes. */
static const char *ts2_level_name(uint32_t level);   /* the Story levels' (below) */

static void ts2_rooms_frame(void)
{
    static uint32_t was = 0xFFFFFFFFu;
    uint32_t level, i, player = ts2_vr_player();
    int which = R_NONE;

    /* Where the player's feet are, for the frame-rate summary's worst
     * moment (vr_openxr.c level_stats). */
    if (player && ts2_vr_ok(player, 0x100))
        xbox_vr_note_pos(TS2_MEMF(player + 0xF0), TS2_MEMF(player + 0xF4), TS2_MEMF(player + 0xF8));
    if (!k_ts2_rando.level)
        return;
    level = TS2_MEM32(k_ts2_rando.level);
    if (level == was)
        return;
    was = level;
    /* The VR governor starts over with every light on: what Siberia's
     * floodlights needed left Aztec's few lights out for the rest of a
     * session. A bright outdoor level (Siberia) is the heaviest for the
     * GPU, and starts with every light the governor can leave out already
     * out: its first seconds, with them on and going out one at a time,
     * were the late ones (choppy from the start, before any move). */
    xbox_vr_level_name(ts2_level_name(level));   /* before the count changes */
    if (ts2_vr_bright_outdoors(level))
        xbox_vr_heavy_level(level);
    else
        xbox_vr_new_level(level);
    ts2_vr_lamps_new_level(level);
    for (i = 0; i < sizeof k_ts2_level_rooms / sizeof k_ts2_level_rooms[0]; i++)
        if (k_ts2_level_rooms[i].level == level)
            which = k_ts2_level_rooms[i].room;
    if (which == R_NONE) {
        xbox_DSoundSetRoom(NULL);
        fprintf(stderr, "[TS2] level %u: no room of its own\n", level);
    } else {
        XboxDSoundRoom room = k_ts2_rooms[which].room;
        room.room += TS2_ROOM_QUIETER;
        if (room.decay_time > TS2_ROOM_LONGEST)
            room.decay_time = TS2_ROOM_LONGEST;
        xbox_DSoundSetRoom(&room);
        fprintf(stderr, "[TS2] level %u: the room is %s\n", level, k_ts2_rooms[which].name);
    }
}

static const char *const k_rando_on[2] = { "Off", "On" };
static const char *const k_rando_mix[2] = { "Off", "Shuffle" };
static const char *const k_rando_numbers[3] = { "Fewer", "Normal", "More" };
/* TOUGHNESS: Weaker and Tougher after the first two, so a choice kept in
 * vr_menu.conf before they were added means what it did. */
static const char *const k_rando_tough[4] = { "Same", "Mixed", "Weaker", "Tougher" };
static const char *const k_rando_twist_counts[3] = { "Off", "One", "Two" };
static const char *const k_rando_music_names[2] = { "Own", "Shuffle" };
static const char *const k_rando_presets[4] = { "Custom", "Mild", "Wild", "Chaos" };
/* LEVEL TWIST: one of the game's own cheats that Story allows (the cheat
 * table's mode masks: all but Skating, allowed nowhere, and Silly Hats,
 * Arcade only), or every ordinary enemy one character (ALL ENEMIES ARE's
 * kinds, 1-6 in k_cheat_enemy_chr). */
typedef struct {
    const char *name;
    int cheat;                  /* the cheat's entry (1-12), or 0 */
    int enemies;                /* ALL ENEMIES ARE's kind, or 0 */
} Ts2RandoTwist;
static const Ts2RandoTwist k_rando_twists[16] = {
    { "Big Heads", 1, 0 }, { "Small Heads", 2, 0 }, { "Big Hands", 3, 0 },
    { "Infinite Ammo", 4, 0 }, { "Paintball", 5, 0 }, { "Fat Characters", 6, 0 },
    { "All Cloaked", 8, 0 }, { "Slow-mo Deaths", 9, 0 }, { "Cardboard", 10, 0 },
    { "Rotating Heads", 11, 0 }, { "Monkeys", 0, 1 }, { "Ducks", 0, 2 }, { "Robofish", 0, 3 },
    { "Gingerbread", 0, 4 }, { "Impersonators", 0, 5 }, { "Handymen", 0, 6 }
};
/* The weapon sets to choose from: the level's own, one at random, then the
 * Arcade's nine named sets in the game's order. */
static const char *const k_rando_sets[17] = {
    "Own", "Random", "Each time", "Assorted", "Plasma", "Classic", "Explosives", "Firestarter",
    "Retro", "Neon", "Rockets", "MapMaker", "Custom 1", "Custom 2", "Custom 3", "Custom 4",
    "Custom 5"
};
static const char *const k_rando_cast[3] = { "Off", "Shuffle", "Any level" };
static uint32_t g_rando_roll;           /* EACH TIME: drawn at each level start */
/* SEED TYPE: Fixed, the SEED row's; Random, a seed drawn afresh at every
 * level start, a restart too (the log's summary line names it). */
static const char *const k_rando_seed_types[2] = { "Fixed", "Random" };
static float g_rando_seed_type;
static float g_rando_on, g_rando_seed = 1.0f, g_rando_weapons = 1.0f, g_rando_spots = 1.0f,
             g_rando_enemies = 1.0f, g_rando_guns = 1.0f, g_rando_numbers = 1.0f,
             g_rando_tough = 1.0f, g_rando_set = 1.0f;   /* the weapon set: Random */
static float g_rando_twist, g_rando_supplies = 1.0f, g_rando_music, g_rando_preset;
static char g_rando_said[128] = "None yet";     /* THIS LEVEL */
static char g_rando_twist_said[64];     /* the twists of the level now loaded, by name */
/* The twists in force: the cheat bits held on (ts2_cheats_frame) and
 * ALL ENEMIES ARE's kind, for the level now loaded. */
static uint32_t g_rando_twist_bits;
static int g_rando_twist_chr;
static int g_rando_env = -1;            /* RECOMP_TS2_RANDO: the seed, 0 none */
static uint32_t g_rando_rng;
static uint32_t g_rando_spawners, g_rando_nspawners, g_rando_level, g_rando_live_seed;
static int g_rando_live;                /* applied to the level now loaded */
/* MUSIC: the row changed (0 none) and what it held; the donor's name for
 * THIS LEVEL. SUPPLIES: the armour shares as the game has them. */
static uint32_t g_rando_music_row, g_rando_music_was[13];
static const char *g_rando_music_from;
static float g_rando_armour_was[8];
static int g_rando_armour_kept;

static void ts2_rando_menu(void)
{
    const char *v = getenv("RECOMP_TS2_RANDO");

    g_rando_env = v && *v ? atoi(v) : 0;
    if (!k_ts2_rando.level_table)
        return;                         /* not found in this release */
    xbox_vr_title_page_at(1, "Randomizer", "Story: shuffled as each level starts");
    xbox_vr_page_choice_at(1, "", "RANDOMIZER", &g_rando_on, k_rando_on, 2);
    xbox_vr_page_choice_at(1, "", "PRESET", &g_rando_preset, k_rando_presets, 4);
    xbox_vr_page_choice_at(1, "", "SEED TYPE", &g_rando_seed_type, k_rando_seed_types, 2);
    xbox_vr_page_option_at(1, "", "SEED", &g_rando_seed, 1.0f, 999.0f, 1.0f);
    xbox_vr_page_text(1, "", "THIS LEVEL", g_rando_said);
    xbox_vr_page_choice_at(1, "WHAT CHANGES", "WEAPON SET", &g_rando_set, k_rando_sets, 17);
    xbox_vr_page_choice_at(1, "WHAT CHANGES", "WEAPONS", &g_rando_weapons, k_rando_mix, 2);
    xbox_vr_page_choice_at(1, "WHAT CHANGES", "PICKUP SPOTS", &g_rando_spots, k_rando_mix, 2);
    xbox_vr_page_choice_at(1, "WHAT CHANGES", "SUPPLIES", &g_rando_supplies, k_rando_numbers, 3);
    xbox_vr_page_choice_at(1, "WHAT CHANGES", "ENEMIES", &g_rando_enemies, k_rando_cast, 3);
    xbox_vr_page_choice_at(1, "WHAT CHANGES", "ENEMY GUNS", &g_rando_guns, k_rando_mix, 2);
    xbox_vr_page_choice_at(1, "WHAT CHANGES", "ENEMY NUMBERS", &g_rando_numbers, k_rando_numbers, 3);
    xbox_vr_page_choice_at(1, "WHAT CHANGES", "TOUGHNESS", &g_rando_tough, k_rando_tough, 4);
    xbox_vr_page_choice_at(1, "WHAT CHANGES", "LEVEL TWIST", &g_rando_twist, k_rando_twist_counts, 3);
    xbox_vr_page_choice_at(1, "WHAT CHANGES", "MUSIC", &g_rando_music, k_rando_music_names, 2);
    {
        /* What each row does, in the menu's right-hand column. */
        static const char *const k_help[][2] = {
            { "RANDOMIZER", "Changes each Story level as it starts, in the ways set below: a new run "
                            "through the same levels. Bosses, characters the story needs, keys, mission "
                            "items, the Uplink, tools and mines stay as they are. A change shows from the "
                            "next level start or restart. Arcade and Challenge are left as the game made "
                            "them." },
            { "SEED TYPE", "Fixed: the changes come from the SEED below, so the same seed gives the same "
                           "levels every time, and a retry is the same as the try before. Random: a new "
                           "seed at every level start, a restart too." },
            { "SEED", "The number the changes are drawn from when SEED TYPE is Fixed. The same number "
                      "gives the same changes: tell a friend yours to play the same run." },
            { "WEAPON SET", "Which guns each level has. Own: its own. Random: one of the Arcade's nine "
                            "sets, or a custom set of yours with guns in it, picked by the seed. Each "
                            "time: the same, but picked afresh at every level start, whatever the seed. "
                            "Or one set by name (an empty custom set picks at random). Each gun becomes "
                            "one of the set's that does the same job." },
            { "WEAPONS", "Shuffle: the guns lying about in the level trade places with each other, each "
                         "with its ammo. Off: each is where the game put it." },
            { "PICKUP SPOTS", "Shuffle: guns, ammo, health and armour lying about trade spots, so they "
                              "turn up in new places. Those at the start stay. Off: as the game placed "
                              "them." },
            { "ENEMIES", "Who the ordinary armed enemies are. Shuffle: each is one of the level's own. "
                         "Any level: four enemies from other Story levels join them, with their own "
                         "voices. Off: as the game has them. Bosses and characters the story needs "
                         "stay as they are." },
            { "ENEMY GUNS", "Shuffle: each armed enemy carries another of the level's guns, one that "
                            "enemies use. Off: the gun the game gave it." },
            { "ENEMY NUMBERS", "Fewer: some guards are not there, groups are smaller, and waves come "
                               "smaller and slower. More: some guards have a second who comes later, "
                               "out of sight, groups are bigger, and waves come bigger and faster. "
                               "Normal: as the game has them." },
            { "TOUGHNESS", "Mixed: each ordinary enemy is tougher or weaker by its own amount, from about "
                           "two thirds to one and a half times the usual health, and a tougher one also "
                           "reacts faster and aims better. Weaker: every one somewhat weaker, slower "
                           "and less steady. Tougher: every one somewhat tougher, quicker and steadier. "
                           "Same: all as the game has them." },
            { "PRESET", "Sets every row below at once. Mild: things trade places, enemies stay as "
                        "tough as usual. Wild: enemies from other levels, more of them, mixed "
                        "toughness, a twist a level and shuffled music. Chaos: a new weapon set every "
                        "start, tougher enemies, fewer supplies and two twists a level. Picking one "
                        "turns the randomizer on. Change any row and it says Custom." },
            { "THIS LEVEL", "What the randomizer did to the Story level now loaded: its seed, its "
                            "weapon set and its twists. None: not a Story level, or the randomizer "
                            "is off." },
            { "SUPPLIES", "How much the guns, ammo and armour lying about give. Fewer: about half "
                          "the rounds, and each armour half what it was. More: about half as many "
                          "rounds again, and half armour three quarters. What you start the level "
                          "with, and what enemies drop, stay. Normal: as the game has them." },
            { "LEVEL TWIST", "One: each level gets a twist, picked by the seed: one of the game's own "
                             "cheats that Story allows (big heads, paintball, cardboard characters, "
                             "slow-motion deaths and more), or every ordinary enemy a monkey, a duck, "
                             "a robofish, a gingerbread man, an impersonator or a handyman. Two: two "
                             "at once. A cheat already on in the CHEATS rows is not picked." },
            { "MUSIC", "Shuffle: each level plays the music of another Story level, picked by the "
                       "seed, and where it changes midway, that level's second track. Cutscenes "
                       "keep their own. Own: its own." },
        };
        size_t i;

        for (i = 0; i < sizeof k_help / sizeof k_help[0]; i++)
            xbox_vr_row_help(k_help[i][0], k_help[i][1]);
    }
}

static int ts2_rando_wanted(void)
{
    if (g_rando_env < 0)
        ts2_rando_menu();
    return k_ts2_rando.level_table && (g_rando_env > 0 || g_rando_on > 0.5f) &&
           TS2_MEM32(k_ts2_rando.mode) == 4;
}

static uint32_t ts2_rando_hash(uint32_t a, uint32_t b);
static uint32_t ts2_rando_hash_roll(void) { return ts2_rando_hash(g_rando_roll, 0x5EEDu); }

static uint32_t ts2_rando_seed(void)
{
    if (g_rando_env > 0)
        return (uint32_t)g_rando_env;
    if (g_rando_seed_type > 0.5f)
        return 1000u + ts2_rando_hash_roll() % 999000u;     /* RANDOM: this start's own */
    return (uint32_t)(g_rando_seed + 0.5f);
}


static int ts2_rando_gun_slot(int32_t s);

/* A set to choose from: 0-8 the Arcade's named sets, 9-13 the player's
 * own custom sets. Its record, or 0 for a custom set that is blank (no
 * gun in it) or a profile not to be read. */
static uint32_t ts2_rando_theme_set(int theme)
{
    uint32_t base, at, set, n, j;
    int gun = 0;

    if (theme >= 0 && theme < 9)
        return k_ts2_rando.named_sets + 0x44u * (uint32_t)theme;
    if (theme < 9 || theme >= 9 + (int)k_ts2_rando.ncustom || !k_ts2_rando.profiles)
        return 0;
    base = TS2_MEM32(k_ts2_rando.profiles);
    at = TS2_MEM32(k_ts2_rando.profile_at);
    if (at > 64)
        return 0;
    set = base + k_ts2_rando.profile_size * at + k_ts2_rando.custom_sets + 0x44u * (uint32_t)(theme - 9);
    if (!ts2_vr_ok(base, 4) || !ts2_vr_ok(set, 0x44))
        return 0;
    n = TS2_MEM32(set + 4);
    for (j = 0; j < n && j < 15; j++)
        gun |= ts2_rando_gun_slot((int32_t)TS2_MEM32(set + 8 + 4 * j));
    return n && n <= 15 && gun ? set : 0;
}

/* The set to use for this level (a theme, 0-13 as above), or -1 for the
 * level's own. RANDOM: one of the named sets and the custom sets that are
 * not blank, by the seed and the level; a custom set chosen by name but
 * blank: the same. RECOMP_TS2_RANDO_SET=<0-15>, as the menu's row, over it. */
static int ts2_rando_set_for(uint32_t level)
{
    const char *v = getenv("RECOMP_TS2_RANDO_SET");
    int at = v && *v ? atoi(v) : (int)(g_rando_set + 0.5f);
    int pool[16], n = 0, t;
    static int test_done;

    if (!test_done && (v = getenv("RECOMP_TS2_RANDO_CUSTOM")) != NULL && *v &&
        k_ts2_rando.profiles && ts2_vr_ok(TS2_MEM32(k_ts2_rando.profiles), 4)) {
        /* RECOMP_TS2_RANDO_CUSTOM=<k>:<slot>,<slot>,... (test): custom set k
         * (1-5) of the profile in use given those slots, as the Arcade's
         * editor would, the rest left unset. */
        uint32_t k = (uint32_t)atoi(v), set, j;
        const char *c = strchr(v, ':');
        test_done = 1;
        if (k >= 1 && k <= k_ts2_rando.ncustom && c) {
            set = TS2_MEM32(k_ts2_rando.profiles) +
                  k_ts2_rando.profile_size * TS2_MEM32(k_ts2_rando.profile_at) +
                  k_ts2_rando.custom_sets + 0x44u * (k - 1);
            for (j = 0; j < 5; j++)
                TS2_MEM32(set + 8 + 4 * j) = 0xFFFFFFFFu;
            for (j = 0; j < 5 && c && *c; j++) {
                TS2_MEM32(set + 8 + 4 * j) = (uint32_t)atoi(c + 1);
                c = strchr(c + 1, ',');
            }
            fprintf(stderr, "[TS2] randomizer test: custom set %u given %s\n", k, strchr(v, ':') + 1);
        }
    }
    if (!k_ts2_rando.named_sets || at <= 0 || at > 16)
        return -1;
    if (at >= 3 && ts2_rando_theme_set(at - 3))
        return at - 3;
    for (t = 0; t < 9 + (int)k_ts2_rando.ncustom && n < 16; t++)
        if (ts2_rando_theme_set(t))
            pool[n++] = t;
    if (!n)
        return -1;
    return pool[(at == 2 ? g_rando_roll : ts2_rando_hash(ts2_rando_seed() ^ 0x5E75u, level)) %
                (uint32_t)n];
}

/* The mounts at a level's start (sub_00086560 USA): with a set chosen for
 * a story level, the shared gun.pak and sounds.pak opened after the
 * level's own pak, so its own files still come first. */
static int ts2_cheat_enemies_on(void);  /* the cheats (below) */
static void ts2_cheat_enemies(void);

static void ts2_rando_mounts(void (*mounts)(void))
{
    int guns, cast, want, cheat;

    mounts();
    want = ts2_rando_wanted();
    cheat = ts2_cheat_enemies_on();     /* ALL ENEMIES ARE: their characters' files */
    if ((!want && !cheat) || !k_ts2_rando.mount)
        return;
    guns = want && ts2_rando_set_for(TS2_MEM32(k_ts2_rando.level)) >= 0;
    /* chr.pak for ANY LEVEL, ALL ENEMIES ARE or a LEVEL TWIST (whose enemy
     * kind is drawn at the level load, after this) */
    cast = ((want && (g_rando_enemies > 1.5f || g_rando_twist > 0.5f)) || cheat) &&
           k_ts2_rando.chr_pak;
    if (!guns && !cast)
        return;
    {
        uint32_t eax = g_eax, ecx = g_ecx, edx = g_edx, ebx = g_ebx, esi = g_esi, edi = g_edi;
        uint32_t paths[3], k, np = 0;
        if (guns)
            paths[np++] = k_ts2_rando.gun_pak;
        if (cast)
            paths[np++] = k_ts2_rando.chr_pak;
        paths[np++] = k_ts2_rando.sounds_pak;
        for (k = 0; k < np; k++) {
            g_esp -= 4;
            TS2_MEM32(g_esp) = 1;
            g_esp -= 4;
            TS2_MEM32(g_esp) = 0;
            g_esp -= 4;
            TS2_MEM32(g_esp) = paths[k];
            g_esp -= 4;
            TS2_MEM32(g_esp) = 0;       /* return address: none */
            k_ts2_rando.mount();
            g_esp += 12;                /* the arguments; the callee popped the return */
        }
        g_eax = eax; g_ecx = ecx; g_edx = edx; g_ebx = ebx; g_esi = esi; g_edi = edi;
        fprintf(stderr, "[TS2] randomizer: level %u: %s%ssounds.pak opened behind its own\n",
                TS2_MEM32(k_ts2_rando.level), guns ? "gun.pak, " : "", cast ? "chr.pak, " : "");
    }
}

static uint32_t ts2_rando_hash(uint32_t a, uint32_t b)
{
    uint32_t h = a * 0x9E3779B1u ^ (b + 0x7F4A7C15u) * 0x85EBCA77u;
    h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12; h *= 0x297A2D39u; h ^= h >> 15;
    return h ? h : 1u;
}

static uint32_t ts2_rando_pick(uint32_t n)
{
    uint32_t x = g_rando_rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    g_rando_rng = x ? x : 0x9E3779B9u;
    return n ? g_rando_rng % n : 0u;
}

/* A weapon slot that is a gun to shuffle: not empty hands, the Fire
 * Extinguisher (14), the ElectroTool (17), the mines and TNT (24-27), the
 * brick (34), the camera (35), the Temporal Uplink (36), the gun powder
 * (38) or the unarmed slots (40, 41). */
static int ts2_rando_gun_slot(int32_t s)
{
    return s >= 1 && s <= 39 && s != 14 && s != 17 && !(s >= 24 && s <= 27) && s != 34 &&
           s != 35 && s != 36 && s != 38;
}

/* A slot the game gives enemies anywhere (the story spawners' guns). */
static int ts2_rando_ai_slot(int32_t s)
{
    static const int8_t k[] = { 1, 2, 3, 5, 6, 7, 8, 9, 11, 12, 13, 15, 16, 18, 20, 21, 22, 28,
                                30, 32, 37, 39 };
    size_t i;
    for (i = 0; i < sizeof k; i++)
        if (k[i] == s)
            return 1;
    return 0;
}

/* A character left as it is: the teams (the undead and zombies 0x16,
 * 0x1B, 0x21, 0x27, 0x2C, 0x2D, 0x36, 0x5D, 0x87; the Splitters 0x37,
 * 0x80, 0xA1; the Barrel Robot 0x10), and those generic code tests by
 * number (the monkey 2, 5, 0x12 Nikolai, 0x2F the SentryBot, 0x31, 0x38,
 * 0x3A, 0x74, 0x7E, 0x8D). */
static int ts2_rando_special_chr(int c)
{
    static const uint8_t k[] = { 0x16, 0x1B, 0x21, 0x27, 0x2C, 0x2D, 0x36, 0x5D, 0x87, 0x37, 0x80,
                                 0xA1, 0x10, 2, 5, 0x12, 0x2F, 0x31, 0x38, 0x3A, 0x74, 0x7E, 0x8D };
    size_t i;
    if (c < 0 || c > 255)
        return 1;
    for (i = 0; i < sizeof k; i++)
        if (k[i] == c)
            return 1;
    return 0;
}

/* The records as the disc has them, kept the first time a level is seen
 * and put back at every level load. */
#define TS2_RANDO_KEPT 24
#define TS2_RANDO_PTR(a) ((void *)((uintptr_t)(uint32_t)(a) + g_xbox_mem_offset))
static struct {
    uint32_t desc, pick, npick, spawn, nspawn, set, list;
    uint8_t *pick_was, *spawn_was, set_was[0x44], list_was[0x7C];
} g_rando_kept[TS2_RANDO_KEPT];
static int g_rando_nkept;

static void ts2_rando_restore(void)
{
    int i;
    for (i = 0; i < g_rando_nkept; i++) {
        memcpy(TS2_RANDO_PTR(g_rando_kept[i].pick), g_rando_kept[i].pick_was,
               (size_t)g_rando_kept[i].npick * 0x20u);
        memcpy(TS2_RANDO_PTR(g_rando_kept[i].spawn), g_rando_kept[i].spawn_was,
               (size_t)g_rando_kept[i].nspawn * 0x50u);
        memcpy(TS2_RANDO_PTR(g_rando_kept[i].set), g_rando_kept[i].set_was, 0x44);
        memcpy(TS2_RANDO_PTR(g_rando_kept[i].list), g_rando_kept[i].list_was, 0x7C);
    }
    if (g_rando_music_row) {
        memcpy(TS2_RANDO_PTR(g_rando_music_row), g_rando_music_was, sizeof g_rando_music_was);
        g_rando_music_row = 0;
    }
    if (g_rando_armour_kept)
        memcpy(TS2_RANDO_PTR(k_ts2_rando_supplies.armour), g_rando_armour_was,
               sizeof g_rando_armour_was);
    g_rando_music_from = NULL;
}

/* The level's story descriptor, or 0. */
static uint32_t ts2_rando_desc(uint32_t level)
{
    int k;
    for (k = 0; k < 64; k++) {
        uint32_t a = k_ts2_rando.level_table + 0x20u * (uint32_t)k;
        if (TS2_MEM32(a + 4) == level && TS2_MEM32(a + 0x10))
            return TS2_MEM32(a + 0x10);
    }
    return 0;
}

/* What a gun slot is for, to swap like for like: 1 a pistol, 2 an automatic
 * or energy gun, 3 a shotgun, 4 a rifle (the scoped ones), 5 heavy (the
 * Flamethrower, the launchers, the Minigun); 0 not a gun. */
static int ts2_rando_role(int32_t s)
{
    switch (s) {
    case 1: case 2: case 3: case 4: case 5: case 6: case 7: case 8: case 18: case 39: return 1;
    case 15: case 16: case 21: case 22: case 28: case 29: case 30: case 31: return 2;
    case 9: case 32: case 33: return 3;
    case 11: case 12: case 37: return 4;
    case 10: case 13: case 19: case 20: case 23: return 5;
    default: return 0;
    }
}

/* The level's set, gun by gun, from the named set `theme`: a gun of the
 * same role where it has one, else any of its guns; for a set place an
 * enemy spawner uses, only one enemies carry (else the gun stays). The
 * Uplink, tools and mines stay. Returns how many changed. */
static int ts2_rando_swap_set(uint32_t set, uint32_t nset, uint32_t spawn, uint32_t nspawn,
                              int theme, uint32_t seed, uint32_t level)
{
    uint32_t named = ts2_rando_theme_set(theme);
    uint32_t nt = named ? TS2_MEM32(named + 4) : 0, i, j, k;
    int32_t ts[16];
    int changed = 0;

    if (nt == 0 || nt > 15)
        return 0;
    for (j = 0; j < nt; j++)
        ts[j] = (int32_t)TS2_MEM32(named + 8 + 4 * j);
    for (i = 0; i < nset; i++) {
        int32_t s = (int32_t)TS2_MEM32(set + 8 + 4 * i), cand[16];
        uint32_t nc = 0;
        int armed = 0, pass;
        if (!ts2_rando_gun_slot(s))
            continue;
        for (k = 0; k < nspawn && !armed; k++)
            armed = TS2_MEM32(spawn + 0x50u * k + 0x10) == i;
        /* the same role first, then any gun; enemies' only ones they carry */
        for (pass = 0; pass < 2 && !nc; pass++)
            for (j = 0; j < nt; j++) {
                if (!ts2_rando_gun_slot(ts[j]) || (armed && !ts2_rando_ai_slot(ts[j])))
                    continue;
                if (pass == 0 && ts2_rando_role(ts[j]) != ts2_rando_role(s))
                    continue;
                cand[nc++] = ts[j];
            }
        if (!nc)
            continue;
        k = ts2_rando_hash(seed ^ 0x5E7u, level * 64u + i) % nc;
        if (cand[k] != s) {
            TS2_MEM32(set + 8 + 4 * i) = (uint32_t)cand[k];
            changed++;
        }
    }
    fprintf(stderr, "[TS2] randomizer: level %u's weapon set from %s:", level,
            k_rando_sets[theme + 3]);
    for (i = 0; i < nset; i++)
        fprintf(stderr, " %d", (int)TS2_MEM32(set + 8 + 4 * i));
    fprintf(stderr, "\n");
    return changed;
}

/* ANY LEVEL: the other story levels' ordinary armed enemies (an armed
 * spawner with no role, its character not a special one), and four of
 * them not already in this level's list added to its end, by the seed.
 * *own_end: where the level's own entries end. Returns how many joined. */
static int ts2_rando_cast(uint32_t list, uint32_t spawn, uint32_t nspawn, uint32_t seed,
                          uint32_t level, uint32_t *own_end)
{
    static int16_t all[64];
    static int nall = -1;
    uint32_t n = TS2_MEM32(list), i, j, k;
    int added = 0, tries;

    (void)spawn; (void)nspawn;
    *own_end = n;
    if (nall < 0) {
        nall = 0;
        for (k = 0; k < 64; k++) {
            uint32_t a = k_ts2_rando.level_table + 0x20u * k, d = TS2_MEM32(a + 0x10);
            uint32_t lv = TS2_MEM32(a + 4), l, ln, sp, sn;
            if (!d || lv == 0 || lv >= 100 || !ts2_vr_ok(d, 0xB0) || TS2_MEM32(d + 8) > 64)
                continue;
            l = k_ts2_rando.char_lists + 0x7Cu * TS2_MEM32(d + 8);
            ln = TS2_MEM32(l);
            sp = TS2_MEM32(d + 0x44);
            sn = TS2_MEM32(d + 0x48);
            if (ln > 30 || sn > 512 || !ts2_vr_ok(sp, sn * 0x50u + 1))
                continue;
            for (i = 0; i < sn; i++) {
                uint32_t r = sp + 0x50u * i, c = TS2_MEM32(r + 0xC);
                int16_t chr;
                if ((int32_t)TS2_MEM32(r) != -1 || (int32_t)TS2_MEM32(r + 0x10) < 0 || c >= ln)
                    continue;
                chr = (int16_t)(TS2_MEM32(l + 4 + 4 * c) & 0xFFFF);
                if (ts2_rando_special_chr(chr))
                    continue;
                for (j = 0; j < (uint32_t)nall && all[j] != chr; j++)
                    ;
                if (j == (uint32_t)nall && nall < 64)
                    all[nall++] = chr;
            }
        }
        fprintf(stderr, "[TS2] randomizer: %d ordinary enemies across the story levels\n", nall);
    }
    g_rando_rng = ts2_rando_hash(seed ^ 0xCA57u, level);
    for (tries = 0; tries < 64 && added < 4 && n < 30 && nall > 0; tries++) {
        int16_t chr = all[ts2_rando_pick((uint32_t)nall)];
        for (i = 0; i < n && (int16_t)(TS2_MEM32(list + 4 + 4 * i) & 0xFFFF) != chr; i++)
            ;
        if (i < n)
            continue;                   /* the level has it already */
        TS2_MEM32(list + 4 + 4 * n) = (uint32_t)(uint16_t)chr;
        n++;
        added++;
        fprintf(stderr, "[TS2] randomizer: level %u's cast joined by chr %d\n", level, chr);
    }
    TS2_MEM32(list) = n;
    return added;
}

/* A level's records kept as the disc has them, the first time it is seen,
 * to be put back at every level load (ts2_rando_restore); the randomizer's
 * and the ALL ENEMIES ARE cheat's. 0 if they could not be. */
static int ts2_rando_keep(uint32_t desc)
{
    uint32_t pick = TS2_MEM32(desc + 0x14), npick = TS2_MEM32(desc + 0x18);
    uint32_t spawn = TS2_MEM32(desc + 0x44), nspawn = TS2_MEM32(desc + 0x48);
    uint32_t set = k_ts2_rando.weapon_sets + 0x44u * TS2_MEM32(desc + 4);
    uint32_t list = k_ts2_rando.char_lists + 0x7Cu * TS2_MEM32(desc + 8);
    int kept;

    if (npick > 256 || nspawn > 512 || TS2_MEM32(desc + 4) > 64 || TS2_MEM32(desc + 8) > 64 ||
        !ts2_vr_ok(pick, npick * 0x20u + 1) || !ts2_vr_ok(spawn, nspawn * 0x50u + 1))
        return 0;
    for (kept = 0; kept < g_rando_nkept && g_rando_kept[kept].desc != desc; kept++)
        ;
    if (kept < g_rando_nkept)
        return 1;
    if (g_rando_nkept == TS2_RANDO_KEPT)
        return 0;
    g_rando_kept[kept].desc = desc;
    g_rando_kept[kept].pick = pick;
    g_rando_kept[kept].npick = npick;
    g_rando_kept[kept].spawn = spawn;
    g_rando_kept[kept].nspawn = nspawn;
    g_rando_kept[kept].set = set;
    memcpy(g_rando_kept[kept].set_was, TS2_RANDO_PTR(set), 0x44);
    g_rando_kept[kept].list = list;
    memcpy(g_rando_kept[kept].list_was, TS2_RANDO_PTR(list), 0x7C);
    g_rando_kept[kept].pick_was = (uint8_t *)malloc(npick * 0x20u + 1);
    g_rando_kept[kept].spawn_was = (uint8_t *)malloc(nspawn * 0x50u + 1);
    if (!g_rando_kept[kept].pick_was || !g_rando_kept[kept].spawn_was)
        return 0;
    memcpy(g_rando_kept[kept].pick_was, TS2_RANDO_PTR(pick), npick * 0x20u);
    memcpy(g_rando_kept[kept].spawn_was, TS2_RANDO_PTR(spawn), nspawn * 0x50u);
    g_rando_nkept++;
    return 1;
}

/* A pickup the player starts the level with, which PICKUP SPOTS and
 * SUPPLIES leave alone: flagged 0x800 (Siberia's and Chicago's), on one of
 * the level's start pads (the story descriptor's +0x24, +0x28 of them, 0x14
 * each, the pad at +4; most levels' start guns, with no flag), or Planet
 * X's start gun, which sits on pad 1334 beside its start pad, 1330. */
static int ts2_rando_start_gear(uint32_t desc, uint32_t level, uint32_t r)
{
    uint32_t pad = TS2_MEM32(r + 0x18), st = TS2_MEM32(desc + 0x24), n = TS2_MEM32(desc + 0x28), i;

    if (TS2_MEM32(r) & 0x800u)
        return 1;
    if (level == 40 && pad == 1334)
        return 1;
    if (n > 0 && n <= 16 && ts2_vr_ok(st, n * 0x14u))
        for (i = 0; i < n; i++)
            if (TS2_MEM32(st + 0x14u * i + 4) == pad)
                return 1;
    return 0;
}

/* SUPPLIES: the amount table's row nearest `scale` times row `row` (the
 * same rounds left at none; the six counts compared by their ratios), or
 * row itself when none is near enough or none goes the way asked. */
static int32_t ts2_rando_amount_row(int32_t row, float scale)
{
    uint32_t tab = k_ts2_rando_supplies.amounts;
    int32_t was[6], best = row, k, j;
    float be = 0.35f, sum0 = 0.0f;

    if (!tab || row < 0 || row >= 70 || !ts2_vr_ok(tab, 70 * 0x18))
        return row;
    for (j = 0; j < 6; j++) {
        was[j] = (int32_t)TS2_MEM32(tab + 0x18u * (uint32_t)row + 4u * (uint32_t)j);
        sum0 += was[j] > 0 ? (float)was[j] : 0.0f;
    }
    for (k = 0; k < 70; k++) {
        float e = 0.0f, sum = 0.0f;
        if (k == row)
            continue;
        for (j = 0; j < 6 && e < 1e8f; j++) {
            int32_t h = (int32_t)TS2_MEM32(tab + 0x18u * (uint32_t)k + 4u * (uint32_t)j);
            if ((was[j] > 0) != (h > 0)) {
                e = 1e9f;               /* a kind of ammo given or taken away */
            } else if (was[j] > 0) {
                float d = logf((float)h / ((float)was[j] * scale));
                e += d * d;
                sum += (float)h;
            }
        }
        if (e < be && (scale < 1.0f ? sum < sum0 : sum > sum0)) {
            be = e;
            best = k;
        }
    }
    return best;
}

/* The level-table index of a level (its music row's), or -1. */
static int ts2_rando_level_index(uint32_t level)
{
    int k;
    for (k = 0; k < 64; k++)
        if (TS2_MEM32(k_ts2_rando.level_table + 0x20u * (uint32_t)k + 4) == level)
            return k;
    return -1;
}

/* MUSIC: the ten Story levels, by number, for a donor's track. */
static const struct { uint32_t level; const char *name; } k_rando_story_levels[10] = {
    { 35, "Siberia" }, { 20, "Chicago" }, { 34, "Notre Dame" }, { 40, "Planet X" },
    { 38, "NeoTokyo" }, { 32, "Wild West" }, { 31, "Atom Smasher" }, { 48, "Aztec" },
    { 41, "Robot Factory" }, { 39, "Spacestation" }
};

static const char *ts2_level_name(uint32_t level)
{
    int k;

    for (k = 0; k < 10; k++)
        if (k_rando_story_levels[k].level == level)
            return k_rando_story_levels[k].name;
    if (level == 36)
        return "Ice Station";           /* an Arcade map (its number follows Siberia's) */
    return level == 100 ? "MapMaker" : NULL;
}

/* MUSIC Shuffle, at the level load: the level's main track (slot 1, and
 * slots 4-6 where they are copies of it) another Story level's, picked by
 * the seed and the level; its second track (slot 2, which Siberia, Notre
 * Dame and Robot Factory switch to midway) the donor's, or the donor's main
 * one where it has none. Cutscene scores (0), Spacestation's cutscene
 * tracks and Aztec's pyramid track (4-6 when not copies), the win and lose
 * jingles (7, 8) and the minigames' (10-12) stay. The row is put back at
 * the next level load, not before: the game reads it again for a track's
 * volume, and a retry opens it again. */
static void ts2_rando_music(uint32_t level, uint32_t seed)
{
    uint32_t rows = k_ts2_rando_supplies.music_rows, row, from, own1, d1, d2, k;
    int idx = ts2_rando_level_index(level), didx, pick, n = 0, cand[10];

    if (!rows || idx < 0)
        return;
    for (k = 0; k < 10; k++)
        if (k_rando_story_levels[k].level != level)
            cand[n++] = (int)k;
    if (n == 10)
        return;                         /* not one of the ten */
    pick = cand[ts2_rando_hash(seed ^ 0x3051u, level) % (uint32_t)n];
    didx = ts2_rando_level_index(k_rando_story_levels[pick].level);
    row = rows + 0x34u * (uint32_t)idx;
    if (didx < 0 || !ts2_vr_ok(row, 0x34) || !ts2_vr_ok(rows + 0x34u * (uint32_t)didx, 0x34))
        return;
    from = rows + 0x34u * (uint32_t)didx;
    d1 = TS2_MEM32(from + 4);
    d2 = TS2_MEM32(from + 8) ? TS2_MEM32(from + 8) : d1;
    if (d1 == 0 || d1 > 0x51 || d2 > 0x51)
        return;                         /* only tracks of music files (ids 1-0x51) */
    memcpy(g_rando_music_was, TS2_RANDO_PTR(row), sizeof g_rando_music_was);
    g_rando_music_row = row;
    own1 = TS2_MEM32(row + 4);
    TS2_MEM32(row + 4) = d1;
    TS2_MEM32(row + 8) = d2;
    for (k = 4; k <= 6; k++)
        if (TS2_MEM32(row + 4 * k) == own1)
            TS2_MEM32(row + 4 * k) = d1;
    g_rando_music_from = k_rando_story_levels[pick].name;
    fprintf(stderr, "[TS2] randomizer: level %u plays %s's music (track %u, then %u; its own %u)\n",
            level, g_rando_music_from, d1, d2, own1);
}

/* SUPPLIES Fewer or More, after the other changes: each gun's and ammo
 * pickup's rounds (not those the player starts with) the amount table's
 * row nearest half or one and a half times its own, and the armour
 * pickups' shares (half 0.25 and full 0.5, or half 0.75; full stays full,
 * the most there is). Enemies' drops and what they carry are as the game
 * has them. Returns how many pickups changed. */
static int ts2_rando_supplies(uint32_t desc, uint32_t level, uint32_t pick, uint32_t npick)
{
    int more = g_rando_supplies > 1.5f, changed = 0, k;
    float scale = more ? 1.5f : 0.5f;
    uint32_t i, arm = k_ts2_rando_supplies.armour;

    for (i = 0; i < npick; i++) {
        uint32_t r = pick + 0x20u * i, t = TS2_MEM32(r + 4);
        int32_t row, to;
        if ((t != 2 && t != 0x40) || ts2_rando_start_gear(desc, level, r))
            continue;
        row = (int32_t)TS2_MEM32(r + 0x10);
        to = ts2_rando_amount_row(row, scale);
        if (to != row) {
            TS2_MEM32(r + 0x10) = (uint32_t)to;
            changed++;
        }
    }
    if (arm && ts2_vr_ok(arm, sizeof g_rando_armour_was)) {
        if (!g_rando_armour_kept) {
            memcpy(g_rando_armour_was, TS2_RANDO_PTR(arm), sizeof g_rando_armour_was);
            g_rando_armour_kept = 1;
        }
        for (k = 0; k < 8; k++) {
            float f = g_rando_armour_was[k];
            if (f > 0.0f && f <= 1.0f)
                TS2_MEMF(arm + 4u * (uint32_t)k) = more ? (f < 1.0f ? 0.75f : 1.0f) : f * 0.5f;
        }
    }
    return changed;
}

static void ts2_rando_apply(void)
{
    uint32_t level = TS2_MEM32(k_ts2_rando.level), seed = ts2_rando_seed(), desc, set, list;
    uint32_t pick, npick, spawn, nspawn, i, j, n, nset, nlist;
    int32_t slots[16];
    int16_t chrs[32];
    uint32_t idx[256], val[256], val2[256], pool[32], npool, aipool[16], naipool;
    int guns = 0, moved = 0, enemies = 0, egs = 0, counts = 0, themed = 0, cast = 0, supplies = 0;
    uint32_t own_end = 0;

    g_rando_live = 0;
    desc = ts2_rando_desc(level);
    if (!ts2_vr_ok(desc, 0xB0))
        return;
    pick = TS2_MEM32(desc + 0x14); npick = TS2_MEM32(desc + 0x18);
    spawn = TS2_MEM32(desc + 0x44); nspawn = TS2_MEM32(desc + 0x48);
    set = k_ts2_rando.weapon_sets + 0x44u * TS2_MEM32(desc + 4);
    list = k_ts2_rando.char_lists + 0x7Cu * TS2_MEM32(desc + 8);
    nset = TS2_MEM32(set + 4);
    nlist = TS2_MEM32(list);
    if (npick > 256 || nspawn > 512 || nset > 15 || nlist > 30 || TS2_MEM32(desc + 4) > 64 ||
        TS2_MEM32(desc + 8) > 64 || !ts2_vr_ok(pick, npick * 0x20u + 1) ||
        !ts2_vr_ok(spawn, nspawn * 0x50u + 1)) {
        fprintf(stderr, "[TS2] randomizer: level %u's records do not look right; left alone\n",
                level);
        return;
    }
    if (!ts2_rando_keep(desc))
        return;
    {
        int theme = ts2_rando_set_for(level);
        if (theme >= 0)
            themed = ts2_rando_swap_set(set, nset, spawn, nspawn, theme, seed, level);
    }
    if (g_rando_enemies > 1.5f && k_ts2_rando.chr_pak)
        cast = ts2_rando_cast(list, spawn, nspawn, seed, level, &own_end);
    nlist = TS2_MEM32(list);
    for (i = 0; i < nset; i++)
        slots[i] = (int32_t)TS2_MEM32(set + 8 + 4 * i);
    for (i = 0; i < nlist; i++)
        chrs[i] = (int16_t)(TS2_MEM32(list + 4 + 4 * i) & 0xFFFF);
    /* Each change draws from its own numbers (the seed, the level and what
     * it is; for a spawner, its index too), so switching one on or off
     * leaves the others as they were. */
    g_rando_rng = ts2_rando_hash(seed, level * 8u + 1u);

    if (g_rando_weapons > 0.5f) {
        /* The guns lying about trade places, each with its ammo row. */
        for (i = n = 0; i < npick && n < 256; i++) {
            uint32_t r = pick + 0x20u * i, w = TS2_MEM32(r + 8);
            if (TS2_MEM32(r + 4) == 2 && w < nset && ts2_rando_gun_slot(slots[w])) {
                idx[n] = r;
                val[n] = w;
                val2[n++] = TS2_MEM32(r + 0x10);
            }
        }
        for (i = n; i > 1; i--) {
            uint32_t k = ts2_rando_pick(i), t = val[i - 1], t2 = val2[i - 1];
            val[i - 1] = val[k]; val2[i - 1] = val2[k];
            val[k] = t; val2[k] = t2;
        }
        for (i = 0; i < n; i++) {
            guns += TS2_MEM32(idx[i] + 8) != val[i];
            TS2_MEM32(idx[i] + 8) = val[i];
            TS2_MEM32(idx[i] + 0x10) = val2[i];
        }
    }
    g_rando_rng = ts2_rando_hash(seed, level * 8u + 2u);
    if (g_rando_spots > 0.5f) {
        /* Guns, ammo, health and armour trade pads; not what the player
         * starts with (ts2_rando_start_gear: most levels' start guns carry
         * no 0x800, so the pad tells) nor those for one or two players
         * only. */
        for (i = n = 0; i < npick && n < 256; i++) {
            uint32_t r = pick + 0x20u * i, t = TS2_MEM32(r + 4), w = TS2_MEM32(r + 8);
            uint32_t f = TS2_MEM32(r);
            if ((f & 0xC0000u) || ts2_rando_start_gear(desc, level, r))
                continue;
            if (t == 0x40 || t == 8 || t == 0x10 || (t == 2 && w < nset && ts2_rando_gun_slot(slots[w]))) {
                idx[n] = r;
                val[n++] = TS2_MEM32(r + 0x18);
            }
        }
        for (i = n; i > 1; i--) {
            uint32_t k = ts2_rando_pick(i), t = val[i - 1];
            val[i - 1] = val[k];
            val[k] = t;
        }
        for (i = 0; i < n; i++) {
            moved += TS2_MEM32(idx[i] + 0x18) != val[i];
            TS2_MEM32(idx[i] + 0x18) = val[i];
        }
    }
    /* The level's own armed enemies, and the set's guns enemies carry. */
    for (i = npool = 0; i < nspawn; i++) {
        uint32_t r = spawn + 0x50u * i, c = TS2_MEM32(r + 0xC);
        if ((int32_t)TS2_MEM32(r) != -1 || (int32_t)TS2_MEM32(r + 0x10) < 0 || c >= nlist ||
            ts2_rando_special_chr(chrs[c]))
            continue;
        for (j = 0; j < npool && pool[j] != c; j++)
            ;
        if (j == npool && npool < 32)
            pool[npool++] = c;
    }
    for (i = own_end; cast && i < nlist && npool < 32; i++)
        pool[npool++] = i;              /* ANY LEVEL: the newcomers too */
    for (i = naipool = 0; i < nset; i++)
        if (ts2_rando_ai_slot(slots[i]) && naipool < 16)
            aipool[naipool++] = i;
    for (i = 0; i < nspawn; i++) {
        uint32_t r = spawn + 0x50u * i, c = TS2_MEM32(r + 0xC), total;
        int armed = (int32_t)TS2_MEM32(r + 0x10) >= 0;
        if ((int32_t)TS2_MEM32(r) != -1 || c >= nlist || ts2_rando_special_chr(chrs[c]))
            continue;
        g_rando_rng = ts2_rando_hash(seed ^ 0xE1u, level * 1000u + i);
        if (armed && g_rando_enemies > 0.5f && npool > 1) {
            uint32_t to = pool[ts2_rando_pick(npool)];
            enemies += to != c;
            TS2_MEM32(r + 0xC) = to;
        }
        g_rando_rng = ts2_rando_hash(seed ^ 0xE2u, level * 1000u + i);
        if (armed && g_rando_guns > 0.5f && naipool > 1) {
            uint32_t to = aipool[ts2_rando_pick(naipool)];
            egs += to != TS2_MEM32(r + 0x10);
            TS2_MEM32(r + 0x10) = to;
        }
        total = TS2_MEM32(r + 0x30);
        g_rando_rng = ts2_rando_hash(seed ^ 0xE3u, level * 1000u + i);
        if (g_rando_numbers < 0.5f || g_rando_numbers > 1.5f) {
            int more = g_rando_numbers > 1.5f;
            uint32_t roll = ts2_rando_pick(100);
            if (total == 0x7FFFFFFFu) {
                /* A wave: one more or one fewer at a time, faster or slower. */
                uint32_t most = TS2_MEM32(r + 0x2C);
                float every = TS2_MEMF(r + 0x34);
                most = more ? (most < 20 ? most + 1 : most) : (most > 1 ? most - 1 : most);
                TS2_MEM32(r + 0x2C) = most;
                if (every > 0.0f && every < 1000.0f)
                    TS2_MEMF(r + 0x34) = every * (more ? 0.75f : 1.4f);
                counts++;
            } else if (total == 1) {
                if (!more && roll < 30) {
                    TS2_MEM32(r + 0x30) = 0;            /* this guard not there */
                    counts++;
                } else if (more && roll < 40) {
                    TS2_MEM32(r + 0x30) = 2;            /* a second, later, out of sight */
                    TS2_MEM32(r + 0x28) |= 0x20u;
                    counts++;
                }
            } else if (total > 1 && total < 1000) {
                uint32_t t = more ? total + (total + 1) / 2 : total - total * 2 / 5;
                TS2_MEM32(r + 0x30) = t ? t : 1;
                counts++;
            }
        }
    }
    if (g_rando_supplies < 0.5f || g_rando_supplies > 1.5f)
        supplies = ts2_rando_supplies(desc, level, pick, npick);
    if (g_rando_music > 0.5f)
        ts2_rando_music(level, seed);
    g_rando_spawners = spawn;
    g_rando_nspawners = nspawn;
    g_rando_level = level;
    g_rando_live_seed = seed;
    g_rando_live = 1;
    fprintf(stderr, "[TS2] randomizer: level %u, seed %u: %d characters from other levels, %d of "
            "its set's guns swapped, %d guns moved between pickups, %d "
            "pickups to other spots, %d pickups' rounds (supplies %s), %d enemies and %d enemy guns "
            "changed, %d spawners' numbers (%s), toughness %s\n", level, seed, cast, themed, guns,
            moved, supplies,
            k_rando_numbers[g_rando_supplies < 0.5f ? 0 : g_rando_supplies > 1.5f ? 2 : 1], enemies,
            egs, counts, k_rando_numbers[g_rando_numbers < 0.5f ? 0 : g_rando_numbers > 1.5f ? 2 : 1],
            k_rando_tough[g_rando_tough < 0.5f || g_rando_tough > 3.5f ? 0
                                                                  : (int)(g_rando_tough + 0.5f)]);
}

/* Level load (sub_000DD430 USA): the records as the disc has them, then the
 * randomizer's changes when it is on and this is Story. */
static void ts2_rando_twists(uint32_t level, uint32_t seed);  /* LEVEL TWIST (below) */
static void ts2_rando_poll(void);

static void ts2_rando_level_load(void (*load)(void))
{
    static uint32_t starts;

    ts2_rando_restore();
    ts2_rando_poll();                   /* a PRESET picked while the menu was not holding the game */
    g_rando_live = 0;
    g_rando_twist_bits = 0;
    g_rando_twist_chr = 0;
    g_rando_roll = ts2_rando_hash((uint32_t)time(NULL) ^ (uint32_t)clock(), ++starts);
    if (ts2_rando_wanted())
        ts2_rando_apply();
    ts2_cheat_enemies();                /* ALL ENEMIES ARE (the cheats, below) */
    if (g_rando_live) {
        int theme = ts2_rando_set_for(g_rando_level);
        ts2_rando_twists(g_rando_level, g_rando_live_seed);
        snprintf(g_rando_said, sizeof g_rando_said, "Seed %u, %s set%s%s%s%s", g_rando_live_seed,
                 theme >= 0 ? k_rando_sets[theme + 3] : "own", g_rando_twist_said[0] ? ", " : "",
                 g_rando_twist_said, g_rando_music_from ? ", music of " : "",
                 g_rando_music_from ? g_rando_music_from : "");
    } else {
        snprintf(g_rando_said, sizeof g_rando_said, "None");
    }
    load();
}

/* ── Cheats ───────────────────────────────────────────────────────────────
 *
 * The game's cheats (big heads among them) and every enemy a monkey (ALL
 * ENEMIES ARE, below), as toggles: a CHEATS tab of the VR menu.
 *
 * The game's own cheats (docs/vr/ts2-game-hooks.md, "Cheats"): a table of
 * 13 at 0x2BDC18 (0x1C each: the name's text, the modes it is allowed in,
 * the challenge that unlocks it), Gun Sounds first (allowed in no mode),
 * then Big Heads, Small Heads, Big Hands, Infinite Ammo, Paintball, Fat
 * Characters, Skating, All Characters Cloaked, Slow Motion Deaths,
 * Cardboard Characters, Rotating Heads, Silly Hats. A cheat is in force
 * when its bit is in three masks: switched on (0x4AD690, the game's Cheats
 * menu), allowed in this game (0x4AD694, set at each level start from the
 * mode) and unlocked (sub_000A9900, from the profile's challenge medals).
 * A row here switches its bit on (and off again, if it was the one that
 * switched it on) and adds it to the unlocked mask (the wrap below), so it
 * needs no unlocking and changes nothing saved; the game's own "allowed"
 * is kept, so a cheat works where the game lets it.
 *
 * ALL ENEMIES ARE (Story): "All enemies are Monkeys" and its kind are rules
 * of the game's challenges, not cheats it can switch on, so here every
 * ordinary enemy's spawner is given that character (the randomizer's way:
 * the level's records kept and put back at each load, chr.pak opened for
 * the character's files). Bosses and the characters a level's own code
 * knows keep theirs. */
typedef struct {
    uint32_t on;                /* the cheats switched on: bit n, table entry n */
    uint32_t allowed;           /* ... and allowed in this game */
} Ts2Cheats;
extern const Ts2Cheats k_ts2_cheats;

static const char *const k_cheat_labels[13] = {
    NULL, "BIG HEADS", "SMALL HEADS", "BIG HANDS", "INFINITE AMMO", "PAINTBALL", "FAT CHARACTERS",
    "SKATING", "ALL CLOAKED", "SLOW-MO DEATHS", "CARDBOARD", "ROTATING HEADS", "SILLY HATS"
};
static float g_cheat_row[13];
static uint32_t g_cheats_forced;        /* the bits these rows hold on */
static const char *const k_cheat_enemy_names[7] = {
    "Off", "Monkeys", "Ducks", "Robofish", "Gingerbread", "Impersonators", "Handymen"
};
/* Their characters (the definitions at 0x2A9C40, by name): the Monkey,
 * Duckman Drake, Robofish, the Gingerbread Man, the Impersonator, the
 * Handyman. */
static const int16_t k_cheat_enemy_chr[7] = { -1, 2, 154, 157, 155, 151, 30 };
static float g_cheat_enemies;

static void ts2_cheats_menu(void)
{
    int k;

    if (!k_ts2_cheats.on)
        return;                         /* not found in this release */
    /* The first of the title's pages, after RULES: how everyone looks,
     * then how the game plays, then who the enemies are. Each row's index
     * into k_cheat_labels, a section's first row starting it. */
    static const struct { int k; const char *heading; } order[12] = {
        { 1, "CHARACTERS" }, { 2, "CHARACTERS" }, { 3, "CHARACTERS" }, { 6, "CHARACTERS" },
        { 11, "CHARACTERS" }, { 12, "CHARACTERS" }, { 8, "CHARACTERS" }, { 10, "CHARACTERS" },
        { 4, "PLAY" }, { 5, "PLAY" }, { 7, "PLAY" }, { 9, "PLAY" },
    };

    xbox_vr_title_page_at(0, "Cheats", "The game's cheats, on or off at any time");
    for (k = 0; k < 12; k++) {
        int c = order[k].k;
        xbox_vr_page_choice_at(0, order[k].heading, k_cheat_labels[c], &g_cheat_row[c], k_rando_on, 2);
        xbox_vr_row_lock(k_cheat_labels[c], &g_ts2_net_game, k_ts2_net_locked);
        xbox_vr_row_help(k_cheat_labels[c], k_ts2_net_why);
    }
    if (k_ts2_rando.level_table && k_ts2_rando.chr_pak)
        xbox_vr_page_choice_at(0, "EVERYONE", "ALL ENEMIES ARE", &g_cheat_enemies, k_cheat_enemy_names, 7);
}

/* Each frame: the rows' cheats switched on, those just turned off switched
 * off again. */
static void ts2_cheats_frame(void)
{
    uint32_t rows = 0, want, on;
    int k;

    if (!k_ts2_cheats.on)
        return;
    for (k = 1; k < 13; k++)
        if (g_cheat_row[k] > 0.5f)
            rows |= 1u << k;
    want = rows;
    if (g_rando_twist_bits && k_ts2_rando.level_table && TS2_MEM32(k_ts2_rando.mode) == 4)
        want |= g_rando_twist_bits;     /* the randomizer's LEVEL TWIST, while Story is played */
    if (g_ts2_net_game)
        want = 0;                       /* a System Link game: only what the game's own menu set */
    on = TS2_MEM32(k_ts2_cheats.on);
    on &= ~(g_cheats_forced & ~want);
    on |= want;
    if (on != TS2_MEM32(k_ts2_cheats.on))
        TS2_MEM32(k_ts2_cheats.on) = on;
    if (want != g_cheats_forced)
        fprintf(stderr, "[TS2] cheats held on: 0x%04X (the VR menu's rows 0x%04X, the randomizer's "
                "twists 0x%04X)\n", want, rows, want & ~rows);
    g_cheats_forced = want;
}

/* The unlocked cheats (sub_000A9900, wrapped): the profile's, and the
 * rows'. */
static void ts2_cheats_unlocked(void (*unlocked)(void))
{
    unlocked();
    g_eax |= g_cheats_forced;
}

/* ALL ENEMIES ARE, at a story level's load: every ordinary armed enemy's
 * spawner given the character (added to the level's list if it is not
 * there). */
static void ts2_cheat_enemies_as(int pick, const char *who);

static void ts2_cheat_enemies(void)
{
    ts2_cheat_enemies_as((int)(g_cheat_enemies + 0.5f), "cheats");
}

/* The same for a kind given (1-6), by `who` (for the log): the row's, or
 * the randomizer's LEVEL TWIST. */
static void ts2_cheat_enemies_as(int pick, const char *who)
{
    uint32_t level = TS2_MEM32(k_ts2_rando.level), desc, spawn, nspawn, list, nlist, i, ci;
    int16_t chr;
    int changed = 0;

    if (pick <= 0 || pick > 6 || TS2_MEM32(k_ts2_rando.mode) != 4)
        return;
    chr = k_cheat_enemy_chr[pick];
    desc = ts2_rando_desc(level);
    if (!ts2_vr_ok(desc, 0xB0) || !ts2_rando_keep(desc))
        return;
    spawn = TS2_MEM32(desc + 0x44);
    nspawn = TS2_MEM32(desc + 0x48);
    list = k_ts2_rando.char_lists + 0x7Cu * TS2_MEM32(desc + 8);
    nlist = TS2_MEM32(list);
    if (nspawn > 512 || nlist > 30 || !ts2_vr_ok(spawn, nspawn * 0x50u + 1))
        return;
    for (ci = 0; ci < nlist && (int16_t)(TS2_MEM32(list + 4 + 4 * ci) & 0xFFFF) != chr; ci++)
        ;
    if (ci == nlist) {
        if (nlist >= 30)
            return;
        TS2_MEM32(list + 4 + 4 * nlist) = (uint32_t)(uint16_t)chr;
        TS2_MEM32(list) = ++nlist;
    }
    for (i = 0; i < nspawn; i++) {
        uint32_t r = spawn + 0x50u * i, c = TS2_MEM32(r + 0xC);
        if ((int32_t)TS2_MEM32(r) != -1 || (int32_t)TS2_MEM32(r + 0x10) < 0 || c >= nlist ||
            c == ci || ts2_rando_special_chr((int16_t)(TS2_MEM32(list + 4 + 4 * c) & 0xFFFF)))
            continue;
        TS2_MEM32(r + 0xC) = ci;
        changed++;
    }
    fprintf(stderr, "[TS2] %s: level %u: all enemies are %s (chr %d): %d spawners\n", who, level,
            k_cheat_enemy_names[pick], chr, changed);
}

static int ts2_cheat_enemies_on(void)
{
    return k_ts2_rando.level_table && k_ts2_rando.chr_pak && g_cheat_enemies > 0.5f &&
           TS2_MEM32(k_ts2_rando.mode) == 4;
}

/* LEVEL TWIST, at a story level's load after the randomizer's changes: one
 * or two twists (the row), drawn by the seed and the level, so a Fixed seed
 * gives each level the same ones again. Not two that undo each other (big
 * and small heads), not two kinds of enemy, not a cheat already on (the
 * CHEATS rows or the game's own menu), and no enemy kind while ALL ENEMIES
 * ARE is set. A cheat is held on by ts2_cheats_frame while Story is played
 * (the game's own allowed mask, from the cheat table's modes, lets these
 * ten act in Story) and dropped at the next level load; an enemy kind is
 * given to the spawners as ALL ENEMIES ARE gives it (the records kept and
 * put back at each load, chr.pak opened by ts2_rando_mounts). */

static void ts2_rando_twists(uint32_t level, uint32_t seed)
{
    int want = (int)(g_rando_twist + 0.5f), got = 0, tries;
    uint32_t game_on = k_ts2_cheats.on ? TS2_MEM32(k_ts2_cheats.on) & ~g_cheats_forced : 0;

    g_rando_twist_bits = 0;
    g_rando_twist_chr = 0;
    g_rando_twist_said[0] = 0;
    if (want <= 0)
        return;
    g_rando_rng = ts2_rando_hash(seed ^ 0x7715u, level);
    for (tries = 0; tries < 64 && got < want && got < 2; tries++) {
        const Ts2RandoTwist *t = &k_rando_twists[ts2_rando_pick(16)];
        if (t->cheat) {
            uint32_t bit = 1u << t->cheat;
            if (!k_ts2_cheats.on || (g_rando_twist_bits & bit) || g_cheat_row[t->cheat] > 0.5f ||
                (game_on & bit))
                continue;
            if ((t->cheat == 1 && (g_rando_twist_bits & 4u)) ||
                (t->cheat == 2 && (g_rando_twist_bits & 2u)))
                continue;               /* big and small heads */
            g_rando_twist_bits |= bit;
        } else {
            if (g_rando_twist_chr || g_cheat_enemies > 0.5f || !k_ts2_rando.chr_pak)
                continue;
            g_rando_twist_chr = t->enemies;
        }
        snprintf(g_rando_twist_said + strlen(g_rando_twist_said),
                 sizeof g_rando_twist_said - strlen(g_rando_twist_said), "%s%s", got ? " + " : "",
                 t->name);
        got++;
    }
    if (g_rando_twist_chr)
        ts2_cheat_enemies_as(g_rando_twist_chr, "randomizer's twist");
    fprintf(stderr, "[TS2] randomizer: level %u's twist%s: %s (cheats 0x%04X)\n", level,
            got > 1 ? "s" : "", got ? g_rando_twist_said : "none to pick", g_rando_twist_bits);
}

/* PRESET: the rows of WHAT CHANGES it sets, and each preset's choices for
 * them (Mild, Wild, Chaos), as indices into the rows' own names. */
static float *const k_rando_preset_rows[10] = {
    &g_rando_set, &g_rando_weapons, &g_rando_spots, &g_rando_supplies, &g_rando_enemies,
    &g_rando_guns, &g_rando_numbers, &g_rando_tough, &g_rando_twist, &g_rando_music
};
static const uint8_t k_rando_preset_values[3][10] = {
    /* set, weapons, spots, supplies, enemies, guns, numbers, toughness, twist, music */
    { 1, 1, 1, 1, 1, 1, 1, 0, 0, 0 },  /* Mild: Random set, shuffles, all else as usual */
    { 1, 1, 1, 1, 2, 1, 2, 1, 1, 1 },  /* Wild: Any level, More, Mixed, one twist, music */
    { 2, 1, 1, 0, 2, 1, 2, 3, 2, 1 },  /* Chaos: Each time, Fewer supplies, Tougher, two */
};

/* PRESET, from the menu's tick and at each level load: a preset just picked
 * sets its rows (and the randomizer on); a row changed away from the
 * preset's choice makes it Custom. */
static void ts2_rando_poll(void)
{
    static int last = -1;
    int p = (int)(g_rando_preset + 0.5f), k;

    if (last < 0)
        last = p;                       /* as kept in vr_menu.conf */
    if (p >= 1 && p <= 3 && p != last) {
        for (k = 0; k < 10; k++)
            *k_rando_preset_rows[k] = (float)k_rando_preset_values[p - 1][k];
        g_rando_on = 1.0f;
        fprintf(stderr, "[TS2] randomizer: preset %s\n", k_rando_presets[p]);
    } else if (p >= 1 && p <= 3) {
        for (k = 0; k < 10; k++)
            if (fabsf(*k_rando_preset_rows[k] - (float)k_rando_preset_values[p - 1][k]) > 0.5f)
                break;
        if (k < 10) {
            g_rando_preset = 0.0f;      /* a row changed: Custom */
            p = 0;
        }
    }
    last = p;
}

/* TOUGHNESS: a character's factor (1: as the game has it), from the
 * spawner it came from (arms+0x1428, set by the spawn, sub_0005EF80). */
static float ts2_rando_tough(uint32_t chr)
{
    uint32_t arms, rec, i;
    float u;

    if (!g_rando_live || g_rando_tough < 0.5f || !ts2_vr_ok(chr, 0x128))
        return 1.0f;
    arms = TS2_MEM32(chr + 0x124);
    if (!ts2_vr_ok(arms, 0x142C))
        return 1.0f;
    rec = TS2_MEM32(arms + 0x1428);
    if (rec < g_rando_spawners || rec >= g_rando_spawners + 0x50u * g_rando_nspawners ||
        (rec - g_rando_spawners) % 0x50u)
        return 1.0f;
    i = (rec - g_rando_spawners) / 0x50u;
    if ((int32_t)TS2_MEM32(rec) != -1)
        return 1.0f;                    /* a character with a role: as it is */
    u = (float)(ts2_rando_hash(g_rando_live_seed ^ 0x5EEDu, g_rando_level * 1000u + i) >> 8) /
        16777216.0f;
    switch ((int)(g_rando_tough + 0.5f)) {
    case 2: return powf(2.0f, u * 0.35f - 0.6f);    /* WEAKER: 0.66 to 0.84 */
    case 3: return powf(2.0f, u * 0.35f + 0.3f);    /* TOUGHER: 1.23 to 1.57 */
    default: return powf(2.0f, u * 1.2f - 0.6f);    /* MIXED: 0.66 to 1.52 */
    }
}

/* A character the ENEMIES knobs apply to: not a player (+0x128). (arms+8,
 * once read here as "a friendly", is the game's team: 1 the undead and
 * zombies whose heads kill them, which a player's body shot hits for a
 * quarter; so ENEMY HEALTH, REACTION TIME and AIM ERROR left Siberia's
 * undead soldiers and its Hybrid Mutants out.) */
static int ts2_play_is_enemy(uint32_t chr)
{
    return ts2_vr_ok(chr, 0x130) && TS2_MEM32(chr + 0x128) == 0;
}

/* A character's health as it spawns, sub_00052550(character), on the
 * float stack: an enemy's scaled. */
static void ts2_play_gore(uint32_t chr, uint32_t region, const char *why);    /* LIMB LOSS (below) */

/* RECOMP_TS2_DRONE_LOG=1 (research): the Splitters (ts2_drone_id) followed
 * from their spawn
 * (the health at spawn, below): once a second, each one's character record
 * (0x200 bytes) and arms record (0x1430), whole the first time and then
 * the words that changed, to compare a run where they fly with one where
 * they hang in the air. */
#define TS2_DRONES 16
extern const uint32_t k_ts2_arms_pool[3];  /* the characters' table (each release's overrides.inc) */
static struct { uint32_t chr, arms; uint8_t c[0x200], a[0x1430]; int seen; } g_ts2_drone[TS2_DRONES];

/* The Splitters: the Reaper Splitter 0x37, the Scourge Splitter 0x7E, the
 * Drone Splitter 0x80, the Baby Drone 0x8E. */
static int ts2_drone_id(int id)
{
    return id == 0x37 || id == 0x7E || id == 0x80 || id == 0x8E;
}

static int ts2_drone_log_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("RECOMP_TS2_DRONE_LOG");
        on = v && *v ? atoi(v) : 0;
    }
    return on;
}

static void ts2_drone_note(uint32_t chr)
{
    uint32_t arms;
    int id, i, free_at = -1;

    if (!ts2_drone_log_on() || !ts2_vr_ok(chr, 0x200))
        return;
    arms = TS2_MEM32(chr + 0x124);
    if (!ts2_vr_ok(arms, 0x1430))
        return;
    id = (int)(int16_t)(TS2_MEM32(arms + 4) & 0xFFFF);
    if (!ts2_drone_id(id))
        return;
    for (i = 0; i < TS2_DRONES; i++) {
        if (g_ts2_drone[i].chr == chr && g_ts2_drone[i].arms == arms)
            return;                         /* followed already */
        if (free_at < 0 && !g_ts2_drone[i].chr)
            free_at = i;
    }
    if (free_at < 0)
        return;
    g_ts2_drone[free_at].chr = chr;
    g_ts2_drone[free_at].arms = arms;
    g_ts2_drone[free_at].seen = 0;
    fprintf(stderr, "[TS2-DRONE] %.3f spawned: slot %d, character %08X, arms %08X, chr id 0x%X\n",
            ts2_vr_seconds(), free_at, chr, arms, id);
}

static void ts2_drone_dump(const char *what, int slot, uint32_t at, uint8_t *keep, uint32_t n, int whole)
{
    uint32_t o;
    char line[1024];
    int len = 0, any = 0;

    for (o = 0; o < n; o += 4) {
        uint32_t v = TS2_MEM32(at + o), was;
        memcpy(&was, keep + o, 4);
        if (whole || v != was) {
            len += snprintf(line + len, sizeof line - (size_t)len, " %03X=%08X", o, v);
            any = 1;
            if (len > 900) {
                fprintf(stderr, "[TS2-DRONE]   %d %s%s\n", slot, what, line);
                len = 0;
            }
        }
        memcpy(keep + o, &v, 4);
    }
    if (len)
        fprintf(stderr, "[TS2-DRONE]   %d %s%s\n", slot, what, line);
    else if (!any)
        fprintf(stderr, "[TS2-DRONE]   %d %s unchanged\n", slot, what);
}

static void ts2_drone_frame(void)
{
    static double next;
    double t;
    int i;

    if (!ts2_drone_log_on())
        return;
    t = ts2_vr_seconds();
    /* RECOMP_TS2_DRONE_LOG=2: each Splitter's place every level frame too,
     * with the frame's ticks: whether it flies or jumps. */
    if (ts2_drone_log_on() == 2) {
        for (i = 0; i < TS2_DRONES; i++) {
            uint32_t chr = g_ts2_drone[i].chr;
            if (chr && ts2_vr_ok(chr, 0x200))
                fprintf(stderr, "[TS2-DRONE] %.3f frame: slot %d at %.2f %.2f %.2f, +30 %08X\n", t, i,
                        (double)TS2_MEMF(chr + 0x58), (double)TS2_MEMF(chr + 0x5C),
                        (double)TS2_MEMF(chr + 0x60), TS2_MEM32(chr + 0x30));
        }
    }
    if (t < next)
        return;
    next = t + 1.0;
    /* The player as the game has it: the eye, the character's place and
     * room, the camera, and the character's record (0x200 bytes, whole the
     * first time and then the words that changed) -- where the enemies
     * are to go. */
    {
        static uint8_t keep[0x200];
        static uint32_t was;
        uint32_t pl = ts2_vr_player(), chr = pl ? TS2_MEM32(pl + TS2P_CHR) : 0;
        uint32_t cam = k_ts2_vr.camera ? TS2_MEM32(k_ts2_vr.camera) : 0;
        if (ts2_vr_ok(pl, 0x900) && ts2_vr_ok(chr, 0x200)) {
            fprintf(stderr, "[TS2-DRONE] %.3f player %08X chr %08X: eye %.2f %.2f %.2f, at %.2f %.2f %.2f, "
                    "room %u, camera %.2f %.2f %.2f\n", t, pl, chr,
                    (double)TS2_MEMF(pl + TS2P_EYE), (double)TS2_MEMF(pl + TS2P_EYE + 4),
                    (double)TS2_MEMF(pl + TS2P_EYE + 8), (double)TS2_MEMF(chr + 0x58),
                    (double)TS2_MEMF(chr + 0x5C), (double)TS2_MEMF(chr + 0x60), TS2_MEM32(pl + 0x87C),
                    ts2_vr_ok(cam, 0x300) ? (double)TS2_MEMF(cam + 0x27C) : 0.0,
                    ts2_vr_ok(cam, 0x300) ? (double)TS2_MEMF(cam + 0x280) : 0.0,
                    ts2_vr_ok(cam, 0x300) ? (double)TS2_MEMF(cam + 0x284) : 0.0);
            ts2_drone_dump("player chr", 99, chr, keep, 0x200, chr != was);
            was = chr;
        }
    }
    /* Every character in the game's table (a spawn the health hook did not
     * see too): each slot's id said when it changes, the Splitters noted. */
    if (k_ts2_arms_pool[0]) {
        static int said_id[128];
        uint32_t base = TS2_MEM32(k_ts2_arms_pool[0]), s;
        for (s = 0; s < k_ts2_arms_pool[2] && s < 128u; s++) {
            uint32_t arms = base + s * k_ts2_arms_pool[1], chr;
            int id;
            if (!ts2_vr_ok(arms, 0x1430))
                break;
            chr = TS2_MEM32(arms + 0x13D0);
            id = (int)(int16_t)(TS2_MEM32(arms + 4) & 0xFFFF);
            if (!chr || !ts2_vr_ok(chr, 0x200) || TS2_MEM32(chr + 0x124) != arms) {
                said_id[s] = 0;
                continue;
            }
            if (said_id[s] != id + 1) {
                said_id[s] = id + 1;
                fprintf(stderr, "[TS2-DRONE] %.3f table slot %u: character %08X, chr id 0x%X, at "
                        "%.2f %.2f %.2f\n", t, s, chr, id, (double)TS2_MEMF(chr + 0x58),
                        (double)TS2_MEMF(chr + 0x5C), (double)TS2_MEMF(chr + 0x60));
            }
            ts2_drone_note(chr);
        }
    }
    for (i = 0; i < TS2_DRONES; i++) {
        uint32_t chr = g_ts2_drone[i].chr, arms = g_ts2_drone[i].arms;
        int id;
        if (!chr)
            continue;
        if (!ts2_vr_ok(chr, 0x200) || TS2_MEM32(chr + 0x124) != arms || !ts2_vr_ok(arms, 0x1430) ||
            !ts2_drone_id(id = (int)(int16_t)(TS2_MEM32(arms + 4) & 0xFFFF))) {
            fprintf(stderr, "[TS2-DRONE] %.3f slot %d gone\n", t, i);
            g_ts2_drone[i].chr = 0;
            continue;
        }
        fprintf(stderr, "[TS2-DRONE] %.3f slot %d chr id 0x%X at %.2f %.2f %.2f\n", t, i, id,
                (double)TS2_MEMF(chr + 0x58), (double)TS2_MEMF(chr + 0x5C), (double)TS2_MEMF(chr + 0x60));
        ts2_drone_dump("chr", i, chr, g_ts2_drone[i].c, 0x200, !g_ts2_drone[i].seen);
        ts2_drone_dump("arms", i, arms, g_ts2_drone[i].a, 0x1430, !g_ts2_drone[i].seen);
        g_ts2_drone[i].seen = 1;
    }
}

static void ts2_play_ai_health(void (*health)(void))
{
    uint32_t chr = TS2_MEM32(g_esp + 4);
    float k = ts2_play(TS2_PLAY_AI_HEALTH);

    health();
    ts2_drone_note(chr);
    if (getenv("RECOMP_TS2_LIMB_TEST"))
        ts2_play_gore(chr, 2, "test");
    if (ts2_play_is_enemy(chr))
        k *= ts2_rando_tough(chr);      /* the randomizer's TOUGHNESS */
    if (g_rando_live && getenv("RECOMP_TS2_RANDO_LOG") && ts2_vr_ok(chr, 0x128)) {
        /* Each spawn as it comes: its spawner, character, gun (arms+0xC8,
         * the slot sub_0005EE00 gave it) and toughness. */
        uint32_t arms = TS2_MEM32(chr + 0x124), rec = 0;
        if (ts2_vr_ok(arms, 0x142C))
            rec = TS2_MEM32(arms + 0x1428);
        fprintf(stderr, "[TS2] randomizer: spawn from spawner %d: chr %d, gun slot %d, health x%.2f\n",
                rec >= g_rando_spawners && rec < g_rando_spawners + 0x50u * g_rando_nspawners
                    ? (int)((rec - g_rando_spawners) / 0x50u) : -1,
                ts2_vr_ok(arms, 8) ? (int)(int16_t)(TS2_MEM32(arms + 4) & 0xFFFF) : -1,
                ts2_vr_ok(arms, 0xCC) ? (int)TS2_MEM32(arms + 0xC8) : -1, (double)k);
    }
    if (k != 1.0f && ts2_play_is_enemy(chr))
        g_fp_stack[g_fp_top] *= k;
}

/* How long an enemy waits before it acts, sub_0005D800(character), in
 * seconds on the float stack. */
static void ts2_play_reaction(void (*delay)(void))
{
    uint32_t chr = TS2_MEM32(g_esp + 4);
    float k = ts2_play(TS2_PLAY_REACTION);

    delay();
    if (ts2_play_is_enemy(chr))
        k /= ts2_rando_tough(chr);      /* a tougher one is quicker */
    if (k != 1.0f && ts2_play_is_enemy(chr))
        g_fp_stack[g_fp_top] *= k;
}

/* An enemy's shot, sub_000B1040(character, ...): the aim error it adds to
 * the spread (its arms' +0x1390) scaled for the shot, then put back. */
/* LIMB LOSS (the DEVELOPER page, for now): head and limb loss for every
 * enemy character. The game takes heads and forearms off its undead only:
 * every hit's part goes through sub_00053A80 (USA), which writes the
 * message's region (+0x3C: 2 the head, 3 the left arm, 4 the right; arms
 * only in Story) and tries to detach that part, which only the undead
 * have as models of their own (heads and forearms, objects 244-272); the
 * detached part is hidden on the body by its bone scaled to a hundredth in
 * the pose code (sub_00016850: arms+0x140C bit 0x40 the head, 0x80 the left
 * forearm, 0x100 the right, the bones from the model's slots, [[model
 * +0x70] + 0x3C / 0x24 / 0x28], the model at the character's +0x3C); the
 * corpse keeps the bits (sub_00048470).
 * ALL: on the killing hit (the death, sub_00051CD0(message), USA), a
 * character that is not a player, not one of the undead (the game's own
 * way stays theirs) and not one a level's code knows by its role (bosses)
 * has the hit part hidden the same way -- nothing flies off, as there is
 * no part model for it, and only the killing hit, so the game's damage and
 * its head-only kills are unchanged. Only where the model has that bone
 * in its slots (a human skeleton). RECOMP_TS2_LIMB_DEBUG=1 logs what is read;
 * RECOMP_TS2_LIMB_TEST=1 (test): every
 * character spawned loses its head at once, to see it. */
static void ts2_play_gore(uint32_t chr, uint32_t region, const char *why)
{
    static int said;
    uint32_t arms, rec, inst, slots, bone, bit, at;

    if (!ts2_vr_ok(chr, 0x130) || TS2_MEM32(chr + 0x128) != 0)
        return;                         /* a player */
    arms = TS2_MEM32(chr + 0x124);
    if (!ts2_vr_ok(arms, 0x1430) || TS2_MEM32(arms + 8) == 1)
        return;                         /* the undead: the game's own */
    rec = TS2_MEM32(arms + 0x1428);
    if (ts2_vr_ok(rec, 4) && (int32_t)TS2_MEM32(rec) != -1)
        return;                         /* a character with a role */
    switch (region) {
    case 2: bit = 0x40; at = 0x3C; break;
    case 3: bit = 0x80; at = 0x24; break;
    case 4: bit = 0x100; at = 0x28; break;
    default: return;
    }
    inst = TS2_MEM32(chr + 0x3C);     /* the model: +4 its bones, +0x70 its slots */
    slots = ts2_vr_ok(inst, 0x74) ? TS2_MEM32(inst + 0x70) : 0;
    bone = ts2_vr_ok(slots, 0x44) ? TS2_MEM32(slots + at) : 0;
    if (getenv("RECOMP_TS2_LIMB_DEBUG"))
        fprintf(stderr, "[TS2] limb debug: chr %08X arms %08X inst %08X slots %08X bone %u "
                "obj+0x2C..0x3C %08X %08X %08X %08X %08X\n", chr, arms, inst, slots, bone,
                TS2_MEM32(chr + 0x2C), TS2_MEM32(chr + 0x30), TS2_MEM32(chr + 0x34),
                TS2_MEM32(chr + 0x38), TS2_MEM32(chr + 0x3C));
    if (bone == 0 || bone > 64)
        return;                         /* no such bone: not a human skeleton */
    TS2_MEM32(arms + 0x140C) |= bit;
    if (said++ < 8)
        fprintf(stderr, "[TS2] limb loss (%s): chr %d loses its %s (bone %u)\n", why,
                (int)(int16_t)(TS2_MEM32(arms + 4) & 0xFFFF),
                region == 2 ? "head" : region == 3 ? "left forearm" : "right forearm", bone);
}

static void ts2_play_death(void (*death)(void))
{
    uint32_t msg = TS2_MEM32(g_esp + 4);

    if (ts2_limb_loss_on() && ts2_vr_ok(msg, 0x40) &&
        (int32_t)TS2_MEM32(msg + 0x18) >= 0)
        ts2_play_gore(TS2_MEM32(msg), TS2_MEM32(msg + 0x3C), "the killing hit");
    death();
}

static void ts2_play_ai_fire(void (*fire)(void))
{
    uint32_t chr = TS2_MEM32(g_esp + 4), arms;
    float k = ts2_play(TS2_PLAY_AIM), e;

    if (ts2_play_is_enemy(chr))
        k /= ts2_rando_tough(chr);      /* ... and steadier */
    if (k == 1.0f || !ts2_play_is_enemy(chr) || !ts2_vr_ok(arms = TS2_MEM32(chr + 0x124), 0x1394)) {
        fire();
        return;
    }
    e = TS2_MEMF(arms + 0x1390);
    TS2_MEMF(arms + 0x1390) = e * k;
    fire();
    if (TS2_MEMF(arms + 0x1390) == e * k)
        TS2_MEMF(arms + 0x1390) = e;
}

/* ── Options: the game's own settings, in the VR menu ────────────────────
 *
 * The game's settings that still do something in VR, in the VR menu -- an
 * OPTIONS tab at first, now each row beside the toolkit's rows it belongs
 * with (a release's menu) -- and in VR the game's own screens for them left
 * out of its menus: Options > Audio/Video Options, Player Options > Controls
 * and Preferences, and the pause menu's Controls and Preferences
 * (ts2_options_item, below). The profiles, statistics, awards, gallery,
 * credits, cutscenes and cheats stay where they are.
 *
 * Where the game keeps them (USA; docs/vr/ts2-game-hooks.md, "Options"):
 *   - Audio/Video: music on 0x2BB85C and sound on 0x2BB860 (0 off, 1 on),
 *     music volume 0x2BB864 and sound volume 0x2BB868 (0 to 16), subtitles
 *     0x35F0AC (0 off, 1 on), HUD border 0x35F0B0 (0 normal, 1 small). The
 *     game reads them as it plays; the music's volume is set from the first
 *     and third by sub_001BA400. A profile keeps a copy in its game block
 *     (profile + 0xE0: +0xDC, +0xE0, +0xE4, +0xE8, +0xF0, +0xF4), read into
 *     the globals when it is loaded (sub_0008E340, sub_0008F1E0) and written
 *     from them when the page is left changed (sub_0009FD20).
 *   - Preferences: the profile's control block (profile + 0x20, 0xC0
 *     bytes), the one a player in a level reads ([player+0x14], set at
 *     0x00143289): +2 flags, 0x04 the stick's click toggling crouch (Hold
 *     without it); +0xB4 weapon change (0 Always, 1 Never, 2 Best, 3 If New,
 *     4 If New and Best). The front end's Controls and Preferences edit a
 *     copy in the player's record (0x4AE680 + n * 0x7AC, +0x59C), copied
 *     from the profile as they open and back when they are left changed
 *     (sub_000A0CF0); both are written here.
 *   - The profiles: 0x20D8 bytes each from [0x493144]; player n's in the
 *     front end is [0x3F4E90 + 4n]. Player 1's is the one here.
 *
 * The rest of the two screens is the game's own looking and aiming, which
 * VR replaces: the view is the head's (inverse look and auto lookahead do
 * nothing), a shot goes where the gun hand points (auto aim does nothing),
 * aim mode is kept off (ts2_vr_aim_mode), the haptics read the game's
 * rumble themselves (its vibration settings do nothing) and the Touch
 * controls are the toolkit's. They are left out of the menu (a release's
 * menu: they were listed as set by VR).
 *
 * A row the player changes is written to the game at once (each frame, and
 * the menu's tick while the menu holds the game); a value the game changes
 * (another profile loaded) shows in its row. The rows are not kept in
 * vr_menu.conf: the profile keeps them, and the game writes the profile to
 * the disk when it next saves it.
 */
typedef struct {
    uint32_t global[6];         /* music on, sound on, music volume, sound volume, subtitles, HUD border */
    uint32_t kept[6];           /* profile + this: each one's copy in the profile */
    uint32_t profiles;          /* [this]: the profiles, profile_size bytes each */
    uint32_t profile_of;        /* [this + 4n]: player n's profile */
    uint32_t profile_size;
    uint32_t controls;          /* profile + this: the control block (+2 flags, +0xB4 weapon change) */
    uint32_t records;           /* player n's front-end record: this + n * record_size */
    uint32_t record_size;
    uint32_t record_controls;   /* record + this: its copy of the control block */
    void (*music_apply)(void);  /* the music's volume set from music on and music volume */
    uint32_t hide[5];           /* the menu items left out in VR, by sub_000F0EC0's return address */
    uint32_t stack_rows;        /* the pause menu's places: [7][6] floats, by slots then slot (below) */
    uint32_t stack_slabs;       /* window + this + k * stack_slab_size: slot k's slab */
    uint32_t stack_slab_size;
} Ts2Options;
extern const Ts2Options k_ts2_options;

enum { OPT_MUSIC, OPT_SOUND, OPT_MUSIC_VOLUME, OPT_SOUND_VOLUME, OPT_SUBTITLES, OPT_BORDER,
       OPT_WEAPON, OPT_CROUCH, OPT_COUNT };
static const int k_opt_top[OPT_COUNT] = { 1, 1, 16, 16, 1, 1, 4, 1 };     /* each one's highest */
static const char *const k_opt_border[2] = { "Normal", "Small" };
static const char *const k_opt_weapon[5] = { "Always", "Never", "Best", "If new", "New & best" };
static const char *const k_opt_crouch[2] = { "Toggle", "Hold" };
static float g_opt_row[OPT_COUNT];      /* the rows */
static float g_opt_was[OPT_COUNT];      /* each as the game last had it */
static int g_opt_seen[OPT_COUNT];       /* read from the game once */
static int g_opt_on;                    /* the page is there */
static uint32_t g_opt_left_out;         /* the window an item was last left out of (ts2_options_item) */

static void ts2_options_menu(void)
{
    static const char *const k_help[][2] = {
        { "GAME MUSIC", "The game's music, on or off. The game's own setting (Audio/Video "
                        "Options), kept in the profile." },
        { "MUSIC VOLUME", "How loud the game's music is, 0 to 16. Heard as you change it." },
        { "GAME SOUNDS", "The game's sounds, on or off." },
        { "SOUND VOLUME", "How loud the game's sounds are, 0 to 16." },
        { "SUBTITLES", "The game's subtitles, on or off." },
        { "HUD BORDER", "The game's own HUD border setting, Normal or Small, from its Audio/Video "
                        "Options." },
        { "WEAPON CHANGE", "When you pick up a gun, whether the game switches to it: Always, Never, "
                           "only if it is the Best you carry, If new to you, or if New and best." },
        { "CROUCH BUTTON", "What a click of the left stick does: Toggle crouches until the next "
                           "click, Hold crouches while it is held. Crouching in the room works "
                           "with either." },
    };
    size_t i;

    if (!k_ts2_options.global[0])
        return;                         /* not found in this release */
    g_opt_on = 1;
    /* Each with the toolkit's rows it belongs beside, not on a tab of their
     * own (a release's menu): the volumes and subtitles on AUDIO, the crouch
     * button with crouching on COMFORT, the HUD border with the HUD ahead,
     * the weapon change with the player's rules. Music and sounds on or off
     * are folded under VOLUME's "Show N more": a volume of 0 does the same. */
    xbox_vr_page_option_live(XBOX_VR_PAGE_AUDIO, "VOLUME", "MUSIC VOLUME", &g_opt_row[OPT_MUSIC_VOLUME],
                             0.0f, 16.0f, 1.0f);
    xbox_vr_page_option_live(XBOX_VR_PAGE_AUDIO, "VOLUME", "SOUND VOLUME", &g_opt_row[OPT_SOUND_VOLUME],
                             0.0f, 16.0f, 1.0f);
    xbox_vr_page_choice_live(XBOX_VR_PAGE_AUDIO, "VOLUME", "GAME MUSIC", &g_opt_row[OPT_MUSIC], k_rando_on, 2);
    xbox_vr_page_choice_live(XBOX_VR_PAGE_AUDIO, "VOLUME", "GAME SOUNDS", &g_opt_row[OPT_SOUND], k_rando_on, 2);
    xbox_vr_page_advanced(XBOX_VR_PAGE_AUDIO, "VOLUME", "GAME MUSIC");
    xbox_vr_page_advanced(XBOX_VR_PAGE_AUDIO, "VOLUME", "GAME SOUNDS");
    xbox_vr_page_choice_live(XBOX_VR_PAGE_AUDIO, "SUBTITLES", "SUBTITLES", &g_opt_row[OPT_SUBTITLES],
                             k_rando_on, 2);
    xbox_vr_page_choice_live(XBOX_VR_PAGE_COMFORT, "CROUCHING", "CROUCH BUTTON", &g_opt_row[OPT_CROUCH],
                             k_opt_crouch, 2);
    xbox_vr_page_choice_live(XBOX_VR_PAGE_HUD, "AHEAD", "HUD BORDER", &g_opt_row[OPT_BORDER], k_opt_border, 2);
    xbox_vr_page_choice_live(XBOX_VR_PAGE_GAMEPLAY, "YOU", "WEAPON CHANGE", &g_opt_row[OPT_WEAPON],
                             k_opt_weapon, 5);
    for (i = 0; i < sizeof k_help / sizeof k_help[0]; i++)
        xbox_vr_row_help(k_help[i][0], k_help[i][1]);
}

/* Player 1's profile, or 0 while there is none to read. */
static uint32_t ts2_opt_profile(void)
{
    const Ts2Options *O = &k_ts2_options;
    uint32_t base = TS2_MEM32(O->profiles), idx = TS2_MEM32(O->profile_of), p;

    if (!base || idx >= 16u)
        return 0;
    p = base + idx * O->profile_size;
    return ts2_vr_ok(p, O->profile_size) ? p : 0;
}

/* A setting as the game has it now, or -1 when it has none (no profile). */
static int ts2_opt_game(int k, uint32_t prof)
{
    const Ts2Options *O = &k_ts2_options;
    int v;

    if (k < OPT_WEAPON)
        v = (int)TS2_MEM32(O->global[k]);
    else if (!prof)
        return -1;
    else if (k == OPT_WEAPON)
        v = (int)TS2_MEM32(prof + O->controls + 0xB4);
    else
        v = ((uint16_t)TS2_MEM16(prof + O->controls + 2) & 4u) ? 0 : 1;     /* Toggle, Hold */
    return v < 0 ? 0 : v > k_opt_top[k] ? k_opt_top[k] : v;
}

/* The music's volume set again, from music on and music volume
 * (sub_001BA400: no arguments; it pops its return). */
static void ts2_opt_music(void)
{
    uint32_t eax = g_eax, ecx = g_ecx, edx = g_edx, ebx = g_ebx, esi = g_esi, edi = g_edi;

    g_esp -= 4;
    TS2_MEM32(g_esp) = 0;               /* return address: none */
    k_ts2_options.music_apply();
    g_eax = eax; g_ecx = ecx; g_edx = edx; g_ebx = ebx; g_esi = esi; g_edi = edi;
}

/* A control block's setting k (weapon change or crouch) made v. */
static void ts2_opt_control(uint32_t blk, int k, int v)
{
    if (!ts2_vr_ok(blk, 0xC0))
        return;
    if (k == OPT_WEAPON) {
        TS2_MEM32(blk + 0xB4) = (uint32_t)v;
    } else {
        uint16_t f = (uint16_t)TS2_MEM16(blk + 2);
        f = (uint16_t)(v == 0 ? f | 4u : f & ~4u);
        TS2_MEM16(blk + 2) = (int16_t)f;
    }
}

/* Setting k made v in the game: its global and the profile's copy, or the
 * profile's control block, player 1's front-end copy of it and, in a
 * level, the block player 1 reads. */
static void ts2_opt_write(int k, int v, uint32_t prof)
{
    const Ts2Options *O = &k_ts2_options;
    uint32_t player, blk;

    if (k < OPT_WEAPON) {
        TS2_MEM32(O->global[k]) = (uint32_t)v;
        if (prof)
            TS2_MEM32(prof + O->kept[k]) = (uint32_t)v;
        if ((k == OPT_MUSIC || k == OPT_MUSIC_VOLUME) && prof && O->music_apply)
            ts2_opt_music();
        return;
    }
    ts2_opt_control(prof + O->controls, k, v);
    ts2_opt_control(O->records + O->record_controls, k, v);
    player = ts2_vr_player();
    if (player && (blk = TS2_MEM32(player + 0x14)) != prof + O->controls)
        ts2_opt_control(blk, k, v);
}

/* Each frame, and the menu's tick while it holds the game: a row the
 * player changed written to the game, a setting the game changed shown. */
static void ts2_options_poll(void)
{
    uint32_t prof;
    int k, game, v;

    if (!g_opt_on)
        return;
    prof = ts2_opt_profile();
    for (k = 0; k < OPT_COUNT; k++) {
        if ((game = ts2_opt_game(k, prof)) < 0)
            continue;                   /* no profile yet: the row waits */
        if (!g_opt_seen[k]) {
            g_opt_seen[k] = 1;
            g_opt_row[k] = g_opt_was[k] = (float)game;
        } else if (g_opt_row[k] != g_opt_was[k]) {
            v = (int)(g_opt_row[k] + 0.5f);
            v = v < 0 ? 0 : v > k_opt_top[k] ? k_opt_top[k] : v;
            ts2_opt_write(k, v, prof);
            g_opt_row[k] = g_opt_was[k] = (float)v;
            fprintf(stderr, "[TS2] options from the VR menu: setting %d made %d\n", k, v);
        } else if ((float)game != g_opt_was[k]) {
            g_opt_row[k] = g_opt_was[k] = (float)game;
        }
    }
}

/* The VR menu's tick (xbox_vr_set_menu_tick): what runs while the menu
 * holds the game. */
static void ts2_mg_preset_poll(void);

static void ts2_menu_tick(void)
{
    ts2_mg_preset_poll();               /* MapMaker's MADE FOR and PLAYERS */
    ts2_mapgen_poll();
    ts2_options_poll();
    ts2_rando_poll();                   /* the Randomizer's PRESET */
}

/* The game's menu items, sub_000F0EC0(window, height, flags) (wrapped): in
 * VR the ones that open the screens moved to the VR menu are taken out
 * again as they are made. It takes a free item from the pool at [0x4A41A4]
 * (0x8C bytes each, +0 in use), sets it up (+0x28 flags, +0x70 height, +0x68
 * its place: the window's +0x14 grown by the height when flags & 0x100,
 * else +0x20), counts it (window +0x390, +0x394) and links it last in the
 * window's list (head +0x38C, next +4; +8 of the head, or of the last item
 * after it with +0x14 set, points to it). Undone here in that order. Each
 * of these is set up by its caller before the next item is made, and only
 * the item itself is written (its own handler at +0x30, its text, a place
 * in the window's own storage), so the freed item is written to while free
 * and cleared when it is taken again. */
static void ts2_options_item(void (*make)(void))
{
    const Ts2Options *O = &k_ts2_options;
    uint32_t site = TS2_MEM32(g_esp), win = TS2_MEM32(g_esp + 4), height = TS2_MEM32(g_esp + 8);
    uint32_t flags = TS2_MEM32(g_esp + 0xC), head = 0, last = 0, eight = 0, eight_was = 0, item, it;
    static unsigned said;
    int k, hide = 0, which = 0;

    if (xbox_vr_enabled() && site)
        for (k = 0; k < 5; k++)
            if (O->hide[k] == site) {
                hide = 1;
                which = k;
            }
    if (hide && ts2_vr_ok(win, 0x398)) {
        head = TS2_MEM32(win + 0x38C);
        if (head) {
            /* Where the item maker will link it: after `last`, and +8 of `eight`. */
            last = eight = head;
            for (k = 0; k < 256 && ts2_vr_ok(last, 0x8C) && TS2_MEM32(last + 4); k++) {
                last = TS2_MEM32(last + 4);
                if (ts2_vr_ok(last, 0x8C) && TS2_MEM32(last + 0x14))
                    eight = last;
            }
            if (!ts2_vr_ok(last, 0x8C) || !ts2_vr_ok(eight, 0x8C) || TS2_MEM32(last + 4))
                hide = 0;               /* not a list as expected: the item kept */
            else
                eight_was = TS2_MEM32(eight + 8);
        }
    } else {
        hide = 0;
    }
    make();
    item = g_eax;
    if (!hide || !ts2_vr_ok(item, 0x8C))
        return;
    if (!head) {
        if (TS2_MEM32(win + 0x38C) != item)
            return;
        TS2_MEM32(win + 0x38C) = 0;
    } else {
        if (TS2_MEM32(last + 4) != item)
            return;
        TS2_MEM32(last + 4) = 0;
        TS2_MEM32(eight + 8) = eight_was;
    }
    TS2_MEM32(win + 0x390) -= 1;
    TS2_MEM32(win + 0x394) -= 1;
    it = (flags >> 8) & 1u ? win + 0x14 : win + 0x20;
    TS2_MEM32(it) -= height;
    TS2_MEM32(item) = 0;                /* free again */
    g_opt_left_out = win;
    if (!(said & (1u << which))) {
        said |= 1u << which;
        fprintf(stderr, "[TS2] VR: the game's menu item made at %08X left out (in the VR menu)\n", site);
    }
}

/* The pause menu's OPTIONS page closed up, with no blank gap among its
 * entries and the spacing between them even. Its builder (sub_000D6FB0,
 * wrapped) gives its items no height: each is drawn on a slab of its own in
 * the window (window + 0x3B0 + k * 0x3B4 for slot k, the item's +0x5C), the
 * slab's top and bottom (+0x2D8, +0x2DC) and the item's +0x58 taken from
 * three tables of [7][6] floats (0x2CCAA8, 0x2CCB50, 0x2CCBF8), the row the
 * number of slots (6 with Quit, 5 without) and the column the slot: the
 * title, Continue, Controls, Preferences, Restart game, Quit. With Controls
 * and Preferences left out, Restart game and Quit kept their slots below a
 * gap two slots tall.
 *
 * The entries left are spread evenly over the page's own row, the first on
 * its first place and the last on its last: of six, Continue stays on the
 * second, Restart game takes the fourth and Quit stays on the sixth (the
 * title stays on the first), one empty place between each two. Each place
 * is one of the game's own: its top, its bottom and its +0x58 from the same
 * row and column. (First they were put together on the middle places, the
 * third to the fifth.)
 *
 * When: before the page is laid out. The builder ends by calling the
 * menus' layout (sub_000F1160, wrapped), which works out each slab's
 * middle (+0x2E0) and each item's place (+0x60) from the tops and bottoms
 * and has the slabs' shapes made (sub_000F0700). The first try wrote them
 * after the builder returned, so after the layout, and nothing moved (seen
 * in the headset). */
static int g_opt_pause;                 /* inside the pause menu's page builder */

static void ts2_options_restack(uint32_t win)
{
    const Ts2Options *O = &k_ts2_options;
    uint32_t item, slab, off, at, items[6], slot[6];
    int n = 0, j, k, slots = 0, place[6];
    static int said;

    if (!O->stack_rows || !ts2_vr_ok(win, 0x398))
        return;
    item = TS2_MEM32(win + 0x38C);
    for (k = 0; item && k < 64; k++) {
        if (!ts2_vr_ok(item, 0x8C))
            return;
        slab = TS2_MEM32(item + 0x5C);
        off = slab - win - O->stack_slabs;
        if (slab >= win + O->stack_slabs && off % O->stack_slab_size == 0 && off / O->stack_slab_size < 6) {
            if (n == 6)
                return;                 /* more slabs than the tables have */
            slot[n] = off / O->stack_slab_size;
            items[n++] = item;
        }
        item = TS2_MEM32(item + 4);
    }
    /* The row the page was built on: as many slots as its last entry's + 1. */
    for (j = 0; j < n; j++)
        if ((int)slot[j] + 1 > slots)
            slots = (int)slot[j] + 1;
    if (n < 2 || slot[0] != 0 || n >= slots)
        return;                         /* no title first, or nothing left out */
    /* Entry j of the n - 1 left (the title is item 0): from the row's place
     * 1 to its last, slots - 1, evenly, to the nearest place; one alone in
     * the middle. */
    place[0] = 0;
    for (j = 1; j < n; j++)
        place[j] = n > 2 ? 1 + ((j - 1) * (slots - 2) * 2 + (n - 2)) / ((n - 2) * 2) : slots / 2;
    for (j = 1; j < n; j++) {
        at = O->stack_rows + (uint32_t)(slots * 6 + place[j]) * 4u;
        slab = TS2_MEM32(items[j] + 0x5C);
        if (!ts2_vr_ok(slab, O->stack_slab_size))
            continue;
        TS2_MEM32(slab + 0x2D8) = TS2_MEM32(at);                /* top */
        TS2_MEM32(slab + 0x2DC) = TS2_MEM32(at + 6 * 7 * 4);    /* bottom */
        TS2_MEM32(items[j] + 0x58) = TS2_MEM32(at + 2 * 6 * 7 * 4);
    }
    if (!said++) {
        char where[48];
        int len = 0;
        where[0] = 0;
        for (j = 1; j < n && len < (int)sizeof where - 4; j++)
            len += snprintf(where + len, sizeof where - (size_t)len, "%s%d", j > 1 ? ", " : "", place[j] + 1);
        fprintf(stderr, "[TS2] VR: the pause menu's OPTIONS page: its %d entries spread over places %s "
                "of the game's %d, before the page is laid out\n", n - 1, where, slots);
    }
}

/* The menus' layout (sub_000F1160, wrapped): the pause menu's page, as its
 * builder calls it with entries left out, has those left moved first. */
static void ts2_options_layout(void (*layout)(void))
{
    uint32_t win = TS2_MEM32(g_esp + 4);

    if (g_opt_pause && g_opt_left_out && win == g_opt_left_out)
        ts2_options_restack(win);
    layout();
}

static void ts2_options_pause(void (*build)(void))
{
    g_opt_left_out = 0;
    g_opt_pause = 1;
    build();
    g_opt_pause = 0;
    g_opt_left_out = 0;
}

/* ── The MapMaker randomizer ──────────────────────────────────────────────
 *
 * A randomizer for MapMaker, to begin with for multiplayer arenas: its map
 * is played as a multiplayer map through MapMaker, or opened there to edit,
 * and its settings are in the VR menu on a tab of their own (MAPMAKER).
 * GENERATE writes a map save as tools/ts2mapgen.py does (that tool's map
 * was proven on the PC first): it is listed under MapMaker's Load Map (the
 * Xbox hard disk, "Quest Storage" in VR), plays from Play Map, and opens
 * in the editor. docs/vr/ts2-game-hooks.md, section 11, has the format.
 *
 * The map: single-floor tiles grown from a room, each new one joined to an
 * open doorway of the same width, none overlapping, inside the editor's
 * grid (-10..9) and under 95% of each of its memory meter's sums
 * (sub_00114FB0: the tiles' +0x30 against 2400, +0x34 against 4400, +0x38
 * against 200, and sub_00114E80's +0x3C, a third for a repeated type, with
 * 50 for each kind of item and 1 for each repeat, against 3500); player
 * starts, the five guns, their ammo, health and armour on the tiles' own
 * item spots (each tile's pad file in l_100.pak); the settings and the
 * chunks it does not make (story enemy types, logic, palette) from the
 * first built-in map (l_102.pak); each tile's open doorways; a CRC-32 and
 * an HMAC-SHA1 with the zero key, as the game signs a map. Everything is
 * read from the player's own disc at the press. */
typedef struct {
    uint32_t tiles;             /* the tile catalogue: 30 of 0x98 */
    uint32_t save_image;        /* the XBE's mapmakersave section: 4096 bytes */
    /* The game's text for map names (ts2_mg_name): first and last id of its
     * character names, story items, arcade places, story levels; and how
     * many strings to read for place words. */
    uint32_t text_chars[2], text_items[2], text_places[2], text_levels[2], text_all;
    /* MapMaker's music list: 49 bytes, each a track id for settings +0xA
     * (sub_0011A5F0 finds a map's track in it); the first, 0, is the one
     * the built-in arenas have. 0: not known in this release. */
    uint32_t music;
    /* The doorway pads: 30 pointers, one a tile type, each to entries of a
     * pad id (int16), the doorways it serves (uint16 bits) and a drop-target
     * flag (int32), ended by an id <= 0 (sub_0012E440 reads them as a level
     * loads; ts2_mg_walk_check builds the bots' graph from them). 0: not
     * known in this release (the check then has no ties across tiles). */
    uint32_t door_pads;
} Ts2MapGen;
extern const Ts2MapGen k_ts2_mapgen;

/* The kernel's HMAC-SHA1 (xboxrecomp kernel_crypto.c), on host memory. */
extern void xbox_XcHMAC(const unsigned char *key, uint32_t key_len, const unsigned char *d1,
                        uint32_t n1, const unsigned char *d2, uint32_t n2, unsigned char *digest);
/* A guest path opened on the host (xboxrecomp kernel_path.c). */
extern FILE *xbox_guest_fopen(const char *xbox_path, const char *mode);

static const char *const k_mg_seed_types[2] = { "Random", "Fixed" };
/* The five tile sets (settings +8, 0-4), by the names the editor lists them
 * under (texts 2007-2011, in that order). */
static const char *const k_mg_themes[6] = { "Random", "Virtual", "Industrial", "Victorian", "Alien",
                                            "Gothic" };
static const char *const k_mg_sizes[4] = { "Small", "Medium", "Large", "Huge" };
/* What the map is mostly made of (Mixed: the weights drawn for each map),
 * and how many floors it has (Random: one to three). */
static const char *const k_mg_styles[5] = { "Mixed", "Corridors", "Open areas", "Maze", "Rooms" };
static const char *const k_mg_floor_names[4] = { "Random", "One", "Two", "Three" };
/* The lights: a preset of colours (THEME: the tile set's), and how many
 * tiles flicker, switch or pulse (ts2_mg_lights). */
static const char *const k_mg_lightings[8] = { "Plain", "Theme", "Warm", "Cold", "Dim", "Horror",
                                               "Neon", "Random" };
static const char *const k_mg_light_fxs[3] = { "None", "Some", "Lots" };
/* The map's five guns: one of the sets at random, five guns at random, an
 * Arcade set, or one of the player's own custom sets (as the Story
 * randomizer's WEAPON SET). */
static const char *const k_mg_guns[16] = {
    "Random set", "Any guns", "Assorted", "Plasma", "Classic", "Explosives", "Firestarter",
    "Retro", "Neon", "Rockets", "MapMaker", "Custom 1", "Custom 2", "Custom 3", "Custom 4",
    "Custom 5"
};
static float g_mg_seed_type, g_mg_seed = 1.0f, g_mg_theme, g_mg_size = 1.0f, g_mg_guns,
             g_mg_style, g_mg_floors, g_mg_lighting = 1.0f, g_mg_light_fx = 1.0f;
/* More of how a map is made, in cards: the layout, the lights, the items,
 * what the game modes need, and what happens after. "Random" and "By
 * style" keep what the map's style draws for it. */
static const char *const k_mg_loop_names[4] = { "By style", "Few", "Some", "Many" };
static const char *const k_mg_dead_names[3] = { "Keep", "Shorter", "None" };
static const char *const k_mg_lmh[4] = { "Random", "Low", "Medium", "High" };
static const char *const k_mg_braids[4] = { "Random", "None", "Some", "Lots" };
static const char *const k_mg_off_on[2] = { "Off", "On" };
static const char *const k_mg_spreads[3] = { "Usual", "Compact", "Wide" };
static const char *const k_mg_climbs[3] = { "Rare", "Normal", "Often" };
static const char *const k_mg_floor_lights[2] = { "Same", "Per floor" };
static const char *const k_mg_zone_counts[3] = { "One", "Few", "Many" };
static const char *const k_mg_fx_kinds[4] = { "Mixed", "Flicker", "Pulse", "Switch" };
static const char *const k_mg_fx_speeds[4] = { "Mixed", "Slow", "Medium", "Fast" };
static const char *const k_mg_corridor_lights[4] = { "Bit dimmer", "Same", "Dimmer", "Brighter" };
static const char *const k_mg_amounts[4] = { "None", "Fewer", "Normal", "More" };
static const char *const k_mg_places[3] = { "Spread", "In rooms", "High up" };
static const char *const k_mg_start_counts[4] = { "8", "16", "24", "32" };
static const char *const k_mg_musics[2] = { "Tile set", "Random" };
static const char *const k_mg_name_kinds[5] = { "Mixed", "Characters", "Places", "Story items", "Seed" };
static const char *const k_mg_several[3] = { "One", "Three", "Five" };
static float g_mg_loops, g_mg_dead_ends, g_mg_twist, g_mg_branch, g_mg_braid, g_mg_big_hall,
             g_mg_spread, g_mg_climbing = 1.0f;
static float g_mg_floor_light = 1.0f, g_mg_light_zones = 1.0f, g_mg_fx_kind, g_mg_fx_speed,
             g_mg_bright = 100.0f, g_mg_corridor_light;
static float g_mg_gun_items = 2.0f, g_mg_ammo = 2.0f, g_mg_health = 2.0f, g_mg_armour = 2.0f,
             g_mg_powerups = 1.0f, g_mg_place, g_mg_starts, g_mg_team_starts = 1.0f, g_mg_bases = 1.0f,
             g_mg_bag = 1.0f, g_mg_teleports = 1.0f, g_mg_zones = 1.0f;
static float g_mg_music, g_mg_name_kind, g_mg_several, g_mg_keep;
/* MADE FOR and PLAYERS set other rows (ts2_mg_preset_poll); MIRRORED and
 * FAIR STARTS are how the map is laid out and its items placed. */
static const char *const k_mg_made_for[8] = { "Custom", "Deathmatch", "Team games", "Capture the Bag",
                                              "Bag Tag", "Zones", "Everything", "Story" };
static const char *const k_mg_players[4] = { "Custom", "2 to 4", "5 to 8", "9 to 16" };
/* STORY MISSION (ts2_ms_place): Random picks one of the three by the seed. */
static const char *const k_mg_story[5] = { "Off", "Random", "Hunt", "Fetch", "Hunt and fetch" };
static float g_mg_made_for, g_mg_players, g_mg_mirror, g_mg_fair, g_mg_story;
/* All of them as one job reads them, taken at the press (a row changed
 * while maps are being made changes the next press's). */
static struct {
    int size, loops, dead, twist, branch, braid, hall, spread, climb;
    int floor_light, light_zones, fx_kind, fx_speed, corridor_light;
    float bright;
    int guns, ammo, health, armour, powerups, place, starts, teams, bases, bag, teleports, zones;
    int music, names, several, keep, mirror, fair, story;
} g_mo;
/* The last map drawn beside the rows: each floor from above, its tiles in
 * their lights' colours, its items as dots (ts2_mg_draw). */
#define MG_SHAPES 512
static XboxVrShape g_mg_shapes[MG_SHAPES];
static int g_mg_nshapes;
static char g_mg_caption[64] = "Press GENERATE: the map is drawn here, each floor from above.";
static int g_mg_presses, g_mg_done;
static char g_mg_said[24];
/* The job's progress bar and what it is doing; the last map made. */
static float g_mg_frac;
static char g_mg_stage[24] = "Ready", g_mg_last[32] = "None yet", g_mg_made[24] = "";
static const char g_mg_where[] = "MapMaker: Load Map";

static void ts2_maplist_menu(void);    /* the map lists (below) */

/* What each row does, shown beside the rows while it is highlighted. */
static void ts2_mapgen_help(void)
{
    static const char *const k_help[][2] = {
        { "GENERATE", "Makes a new map with the settings below and saves it in Quest Storage. It "
                      "takes a few seconds; the bar shows each step." },
        { "Progress", "What the generator is doing, and whether the last map was made." },
        { "Last map", "The last map made, drawn beside: each floor from above, the tiles in their "
                      "lights' colours, the items as dots (white starts, red and blue teams and bases, "
                      "yellow the bag, purple zones, cyan teleports, orange guns and ammo, green health "
                      "and armour, pink power-ups)." },
        { "Made of", "How many tiles and floors the last map has." },
        { "Find it in", "MapMaker, Load Map, then Play Map. Arcade's custom games list it too." },
        { "MAP SEED TYPE", "Random makes a different map each time. Fixed makes it from MAP SEED, so the "
                           "same seed and settings make the same map again." },
        { "MAP SEED", "The number a Fixed map is made from." },
        { "THEME", "The tile set: Virtual, Industrial, Victorian, Alien or Gothic. Random picks one." },
        { "STYLE", "What the map is mostly made of: corridors, open areas, a maze or rooms. Mixed draws "
                   "a different blend for each map." },
        { "FLOORS", "How many floors, joined by ramps and stairs. Random picks one to three." },
        { "SIZE", "How many tiles to aim for: about 24, 38 or 54. Huge keeps building until MapMaker's "
                  "memory meter is nearly full." },
        { "MADE FOR", "Sets the game-mode rows for one kind of game: Deathmatch (starts only), Team "
                      "games (team starts, mirrored), Capture the Bag (bases too), Bag Tag (the bag), "
                      "Zones (zones and team starts, mirrored), Everything (all of them, as at "
                      "first) or Story (a mission, below). Change one of those rows and it says "
                      "Custom." },
        { "STORY MISSION", "Makes the map a one-player mission, played from Arcade's MapMaker maps "
                           "as Story. Hunt: kill every enemy, then get to the exit. Fetch: find "
                           "one to three story items, guarded, then get to the exit. Hunt and "
                           "fetch: both. Random: one of the three. The exit is the room far from "
                           "the start where a green light pulses. The map has one start and no "
                           "team starts, bases, bag or zones." },
        { "PLAYERS", "Sets SIZE and PLAYER STARTS for how many will play: 2 to 4 a small map with 8 "
                     "starts, 5 to 8 a medium one with 16, 9 to 16 a large one with 24. Change either "
                     "row and it says Custom." },
        { "MIRRORED", "The map's two halves the same, one turned half round, joined in the middle: "
                      "each team's end, base and starts, and the items on each side, match the "
                      "other's. The map has about as many tiles as one of its SIZE, half on each side." },
        { "FAIR STARTS", "The lightest of the map's guns go beside the starts, one a start in turn "
                         "(as many as half the guns), and the heaviest go halfway between the two "
                         "teams' ends, or, with no team ends, as far from every start as they can." },
        { "LOOPS", "Corridors added at the end between open doorways, so there are more ways round. By "
                   "style uses the style's own number." },
        { "DEAD ENDS", "Corridors that lead nowhere. Shorter cuts each back by one piece; None cuts them "
                       "all away." },
        { "TWISTING", "How often a corridor turns a corner." },
        { "BRANCHING", "How often a corridor splits at a junction." },
        { "MAZE LOOPS", "How many of a maze's dead ends are opened into the cell beside them, making "
                        "loops in it." },
        { "SPREAD", "Where new pieces are added: Wide grows the map outwards, Compact keeps it close "
                    "round the middle." },
        { "CLIMBING", "How often ramps and stairs join the floors (maps of two floors or more)." },
        { "BIG HALL", "Starts the map from the huge three-storey hall, nine cells across. Needs two "
                      "floors or more, and takes a big share of the memory meter." },
        { "LIGHTING", "The lights' colours: the tile set's theme, warm, cold, dim, horror, neon, plain "
                      "white or random colours." },
        { "FLOOR LIGHTING", "Per floor lights each floor in a scheme of its own: the ground floor in "
                            "LIGHTING's, the floors above each in a different one." },
        { "LIGHT ZONES", "The map is lit in patches, each one colour of the scheme: one colour all "
                         "over, a few patches, or many." },
        { "LIGHT EFFECTS", "How many tiles have lights that flicker, switch or pulse." },
        { "EFFECT KIND", "Which effect those lights have. Mixed picks one for each, as the scheme "
                         "suits." },
        { "EFFECT SPEED", "How fast those lights flicker, switch or pulse." },
        { "BRIGHTNESS %", "Every light made brighter or dimmer, from half to one and a half times." },
        { "CORRIDOR LIGHT", "The single-cell corridor pieces' lights against the rest: a bit dimmer "
                            "(as before), the same, dimmer or brighter." },
        { "MAP WEAPONS", "The map's five guns (Gun 1 to 5): one of the weapon sets, five at random, or "
                         "one of your custom sets." },
        { "GUN PICKUPS", "How many guns lie about the map." },
        { "AMMO", "How much ammo for those guns." },
        { "HEALTH PACKS", "How many health pickups." },
        { "ARMOUR", "How many armour pickups." },
        { "POWER-UPS", "The game's power-ups: none, two kinds, all four, or two of each." },
        { "ITEM PLACES", "Where pickups go: spread over the map, in rooms and open areas rather than "
                         "corridors, or high up on the upper floors." },
        { "PLAYER STARTS", "How many places players and bots start from, spread as far apart as they "
                           "can be." },
        { "TEAM STARTS", "Four red and four blue team starts, at opposite ends of the map." },
        { "BAG BASES", "A red and a blue bag base at opposite ends, so Capture the Bag can be played "
                       "on the map." },
        { "BAG TAG BAG", "One bag near the middle, so Bag Tag can be played on the map." },
        { "TELEPORT PAIRS", "Pairs of teleports, each pair in a colour of its own, its two ends far "
                            "apart (five pairs at most)." },
        { "ZONES", "Four zones, spread out on the bigger tiles, for the games played round zones." },
        { "MUSIC", "The music the built-in arenas have, or a track picked at random from MapMaker's "
                   "list." },
        { "NAME STYLE", "What the map is named after: a character, a place, a story item, any of "
                        "them, or just its seed." },
        { "MAKE SEVERAL", "Makes one, three or five maps with one press, each from the next seed." },
        { "KEEP ON QUEST", "Also copies each new map to the TS2VR/Maps folder, where it stays if the "
                           "game's saves are cleared." },
        { "Map", "The maps in Quest Storage, the game's saves: made here, in MapMaker's editor, or "
                 "brought from elsewhere." },
        { "Copy to folder", "Copies this map to the TS2VR/Maps folder in the headset's storage, "
                            "reachable over USB (Documents\\TS2VR\\Maps on a PC), to keep or share." },
        { "Delete map", "Press twice to delete this map. It is set aside, and DELETED, above, can bring "
                        "it back." },
        { "Copy", "The map copies kept in the TS2VR/Maps folder." },
        { "Put in storage", "Puts this copy in Quest Storage, so MapMaker can load it." },
        { "Delete copy", "Press twice to delete this copy from the folder." },
        { "Folder", "Where the copies are kept." },
    };
    size_t i;

    for (i = 0; i < sizeof k_help / sizeof k_help[0]; i++)
        xbox_vr_row_help(k_help[i][0], k_help[i][1]);
}

static int ts2_mg_opt(float v, int n)
{
    int i = (int)(v + 0.5f);
    return i < 0 ? 0 : i >= n ? n - 1 : i;
}

/* The rows, as a press's job reads them. */
static void ts2_mg_options(void)
{
    g_mo.size = ts2_mg_opt(g_mg_size, 4);
    g_mo.loops = ts2_mg_opt(g_mg_loops, 4);
    g_mo.dead = ts2_mg_opt(g_mg_dead_ends, 3);
    g_mo.twist = ts2_mg_opt(g_mg_twist, 4);
    g_mo.branch = ts2_mg_opt(g_mg_branch, 4);
    g_mo.braid = ts2_mg_opt(g_mg_braid, 4);
    g_mo.hall = ts2_mg_opt(g_mg_big_hall, 2);
    g_mo.spread = ts2_mg_opt(g_mg_spread, 3);
    g_mo.climb = ts2_mg_opt(g_mg_climbing, 3);
    g_mo.floor_light = ts2_mg_opt(g_mg_floor_light, 2);
    g_mo.light_zones = ts2_mg_opt(g_mg_light_zones, 3);
    g_mo.fx_kind = ts2_mg_opt(g_mg_fx_kind, 4);
    g_mo.fx_speed = ts2_mg_opt(g_mg_fx_speed, 4);
    g_mo.corridor_light = ts2_mg_opt(g_mg_corridor_light, 4);
    g_mo.bright = g_mg_bright < 50.0f ? 0.5f : g_mg_bright > 150.0f ? 1.5f : g_mg_bright / 100.0f;
    g_mo.guns = ts2_mg_opt(g_mg_gun_items, 4);
    g_mo.ammo = ts2_mg_opt(g_mg_ammo, 4);
    g_mo.health = ts2_mg_opt(g_mg_health, 4);
    g_mo.armour = ts2_mg_opt(g_mg_armour, 4);
    g_mo.powerups = ts2_mg_opt(g_mg_powerups, 4);
    g_mo.place = ts2_mg_opt(g_mg_place, 3);
    g_mo.starts = ts2_mg_opt(g_mg_starts, 4);
    g_mo.teams = ts2_mg_opt(g_mg_team_starts, 2);
    g_mo.bases = ts2_mg_opt(g_mg_bases, 2);
    g_mo.bag = ts2_mg_opt(g_mg_bag, 2);
    g_mo.teleports = ts2_mg_opt(g_mg_teleports, 6);
    g_mo.zones = ts2_mg_opt(g_mg_zones, 2);
    g_mo.music = ts2_mg_opt(g_mg_music, 2);
    g_mo.names = ts2_mg_opt(g_mg_name_kind, 5);
    g_mo.several = ts2_mg_opt(g_mg_several, 3);
    g_mo.keep = ts2_mg_opt(g_mg_keep, 2);
    g_mo.mirror = ts2_mg_opt(g_mg_mirror, 2);
    g_mo.fair = ts2_mg_opt(g_mg_fair, 2);
    g_mo.story = ts2_mg_opt(g_mg_story, 5);
    if (g_mo.story) {
        /* A Story map is played alone from one Start All: no team starts,
         * bases, bag or zones, and no twin half */
        g_mo.teams = g_mo.bases = g_mo.bag = g_mo.zones = 0;
        g_mo.mirror = 0;
    }
}

/* MADE FOR and PLAYERS, from the menu's tick: one just picked sets its
 * rows; a row changed away from its choice makes it Custom. MADE FOR sets
 * TEAM STARTS, BAG BASES, BAG TAG BAG, ZONES, MIRRORED and FAIR STARTS;
 * PLAYERS sets SIZE and PLAYER STARTS. */
static void ts2_mg_preset_poll(void)
{
    static float *const made_rows[7] = { &g_mg_team_starts, &g_mg_bases, &g_mg_bag, &g_mg_zones,
                                         &g_mg_mirror, &g_mg_fair, &g_mg_story };
    static const uint8_t made[7][7] = {
        { 0, 0, 0, 0, 0, 1, 0 },        /* Deathmatch */
        { 1, 0, 0, 0, 1, 1, 0 },        /* Team games */
        { 1, 1, 0, 0, 1, 1, 0 },        /* Capture the Bag */
        { 0, 0, 1, 0, 0, 1, 0 },        /* Bag Tag */
        { 1, 0, 0, 1, 1, 1, 0 },        /* Zones */
        { 1, 1, 1, 1, 0, 0, 0 },        /* Everything: as the rows were first */
        { 0, 0, 0, 0, 0, 1, 1 },        /* Story: a Random mission (any kind keeps it Story) */
    };
    static float *const player_rows[2] = { &g_mg_size, &g_mg_starts };
    static const uint8_t players[3][2] = { { 0, 0 }, { 1, 1 }, { 2, 2 } };   /* Small 8, Medium 16, Large 24 */
    static int last_made = -1, last_players = -1;
    int m = ts2_mg_opt(g_mg_made_for, 8), p = ts2_mg_opt(g_mg_players, 4), k;

    if (last_made < 0) {
        last_made = m;                  /* as kept in vr_menu.conf */
        last_players = p;
    }
    if (m >= 1 && m != last_made) {
        for (k = 0; k < 7; k++)
            *made_rows[k] = (float)made[m - 1][k];
        fprintf(stderr, "[TS2] MapMaker randomizer: made for %s\n", k_mg_made_for[m]);
    } else if (m >= 1) {
        /* STORY MISSION matches by on or off: Hunt, Fetch and both are Story too */
        for (k = 0; k < 7 && (k == 6 ? (*made_rows[k] > 0.5f) == (made[m - 1][k] > 0)
                                     : fabsf(*made_rows[k] - (float)made[m - 1][k]) < 0.5f); k++)
            ;
        if (k < 7)
            g_mg_made_for = 0.0f, m = 0;
    }
    if (p >= 1 && p != last_players) {
        for (k = 0; k < 2; k++)
            *player_rows[k] = (float)players[p - 1][k];
        fprintf(stderr, "[TS2] MapMaker randomizer: for %s players\n", k_mg_players[p]);
    } else if (p >= 1) {
        for (k = 0; k < 2 && fabsf(*player_rows[k] - (float)players[p - 1][k]) < 0.5f; k++)
            ;
        if (k < 2)
            g_mg_players = 0.0f, p = 0;
    }
    last_made = m;
    last_players = p;
}

static void ts2_mapgen_menu(void)
{
    if (!k_ts2_mapgen.tiles)
        return;                         /* not found in this release */
    xbox_vr_title_page_at(2, "MapMaker", "Arenas made for MapMaker");
    xbox_vr_page_button(2, "", "GENERATE", &g_mg_presses, g_mg_said);
    xbox_vr_page_progress(2, "", "Progress", &g_mg_frac, g_mg_stage);
    xbox_vr_page_text(2, "", "Last map", g_mg_last);
    xbox_vr_page_text(2, "", "Made of", g_mg_made);
    xbox_vr_page_text(2, "", "Find it in", g_mg_where);    /* as written: not "Find IT IN" */
    xbox_vr_page_canvas(2, "THE LAST MAP", g_mg_shapes, &g_mg_nshapes, g_mg_caption);
    xbox_vr_page_choice_at(2, "THE MAP", "MAP SEED TYPE", &g_mg_seed_type, k_mg_seed_types, 2);
    xbox_vr_page_option_at(2, "THE MAP", "MAP SEED", &g_mg_seed, 1.0f, 999.0f, 1.0f);
    xbox_vr_page_choice_at(2, "THE MAP", "THEME", &g_mg_theme, k_mg_themes, 6);
    xbox_vr_page_choice_at(2, "THE MAP", "STYLE", &g_mg_style, k_mg_styles, 5);
    xbox_vr_page_choice_at(2, "THE MAP", "FLOORS", &g_mg_floors, k_mg_floor_names, 4);
    xbox_vr_page_choice_at(2, "THE MAP", "SIZE", &g_mg_size, k_mg_sizes, 4);
    xbox_vr_page_choice_at(2, "THE MAP", "MADE FOR", &g_mg_made_for, k_mg_made_for, 8);
    xbox_vr_page_choice_at(2, "THE MAP", "PLAYERS", &g_mg_players, k_mg_players, 4);
    xbox_vr_page_choice_at(2, "THE MAP", "MIRRORED", &g_mg_mirror, k_mg_off_on, 2);
    xbox_vr_page_choice_at(2, "THE MAP", "FAIR STARTS", &g_mg_fair, k_mg_off_on, 2);
    xbox_vr_page_choice_at(2, "THE MAP", "STORY MISSION", &g_mg_story, k_mg_story, 5);
    xbox_vr_page_choice_at(2, "LAYOUT", "LOOPS", &g_mg_loops, k_mg_loop_names, 4);
    xbox_vr_page_choice_at(2, "LAYOUT", "DEAD ENDS", &g_mg_dead_ends, k_mg_dead_names, 3);
    xbox_vr_page_choice_at(2, "LAYOUT", "TWISTING", &g_mg_twist, k_mg_lmh, 4);
    xbox_vr_page_choice_at(2, "LAYOUT", "BRANCHING", &g_mg_branch, k_mg_lmh, 4);
    xbox_vr_page_choice_at(2, "LAYOUT", "MAZE LOOPS", &g_mg_braid, k_mg_braids, 4);
    xbox_vr_page_choice_at(2, "LAYOUT", "SPREAD", &g_mg_spread, k_mg_spreads, 3);
    xbox_vr_page_choice_at(2, "LAYOUT", "CLIMBING", &g_mg_climbing, k_mg_climbs, 3);
    xbox_vr_page_choice_at(2, "LAYOUT", "BIG HALL", &g_mg_big_hall, k_mg_off_on, 2);
    xbox_vr_page_choice_at(2, "LIGHTS", "LIGHTING", &g_mg_lighting, k_mg_lightings, 8);
    xbox_vr_page_choice_at(2, "LIGHTS", "FLOOR LIGHTING", &g_mg_floor_light, k_mg_floor_lights, 2);
    xbox_vr_page_choice_at(2, "LIGHTS", "LIGHT ZONES", &g_mg_light_zones, k_mg_zone_counts, 3);
    xbox_vr_page_choice_at(2, "LIGHTS", "LIGHT EFFECTS", &g_mg_light_fx, k_mg_light_fxs, 3);
    xbox_vr_page_choice_at(2, "LIGHTS", "EFFECT KIND", &g_mg_fx_kind, k_mg_fx_kinds, 4);
    xbox_vr_page_choice_at(2, "LIGHTS", "EFFECT SPEED", &g_mg_fx_speed, k_mg_fx_speeds, 4);
    xbox_vr_page_option_at(2, "LIGHTS", "BRIGHTNESS %", &g_mg_bright, 50.0f, 150.0f, 10.0f);
    xbox_vr_page_choice_at(2, "LIGHTS", "CORRIDOR LIGHT", &g_mg_corridor_light, k_mg_corridor_lights, 4);
    xbox_vr_page_choice_at(2, "ITEMS", "MAP WEAPONS", &g_mg_guns, k_mg_guns, 16);
    xbox_vr_page_choice_at(2, "ITEMS", "GUN PICKUPS", &g_mg_gun_items, k_mg_amounts, 4);
    xbox_vr_page_choice_at(2, "ITEMS", "AMMO", &g_mg_ammo, k_mg_amounts, 4);
    xbox_vr_page_choice_at(2, "ITEMS", "HEALTH PACKS", &g_mg_health, k_mg_amounts, 4);
    xbox_vr_page_choice_at(2, "ITEMS", "ARMOUR", &g_mg_armour, k_mg_amounts, 4);
    xbox_vr_page_choice_at(2, "ITEMS", "POWER-UPS", &g_mg_powerups, k_mg_amounts, 4);
    xbox_vr_page_choice_at(2, "ITEMS", "ITEM PLACES", &g_mg_place, k_mg_places, 3);
    xbox_vr_page_choice_at(2, "GAME MODES", "PLAYER STARTS", &g_mg_starts, k_mg_start_counts, 4);
    xbox_vr_page_choice_at(2, "GAME MODES", "TEAM STARTS", &g_mg_team_starts, k_mg_off_on, 2);
    xbox_vr_page_choice_at(2, "GAME MODES", "BAG BASES", &g_mg_bases, k_mg_off_on, 2);
    xbox_vr_page_choice_at(2, "GAME MODES", "BAG TAG BAG", &g_mg_bag, k_mg_off_on, 2);
    xbox_vr_page_option_at(2, "GAME MODES", "TELEPORT PAIRS", &g_mg_teleports, 0.0f, 5.0f, 1.0f);
    xbox_vr_page_choice_at(2, "GAME MODES", "ZONES", &g_mg_zones, k_mg_off_on, 2);
    xbox_vr_page_choice_at(2, "AFTER MAKING", "MUSIC", &g_mg_music, k_mg_musics, 2);
    xbox_vr_page_choice_at(2, "AFTER MAKING", "NAME STYLE", &g_mg_name_kind, k_mg_name_kinds, 5);
    xbox_vr_page_choice_at(2, "AFTER MAKING", "MAKE SEVERAL", &g_mg_several, k_mg_several, 3);
    xbox_vr_page_choice_at(2, "AFTER MAKING", "KEEP ON QUEST", &g_mg_keep, k_mg_off_on, 2);
    /* What most players leave as it is, under ADVANCED SETTINGS (a
     * release's menu): the first of each card is shown. */
    xbox_vr_page_advanced(2, "", "Made of");
    xbox_vr_page_advanced(2, "THE MAP", "MAP SEED TYPE");
    xbox_vr_page_advanced(2, "THE MAP", "MAP SEED");
    xbox_vr_page_advanced(2, "LAYOUT", NULL);
    xbox_vr_page_advanced(2, "GAME MODES", NULL);
    xbox_vr_page_advanced(2, "AFTER MAKING", NULL);
    {
        static const char *const lights[] = { "FLOOR LIGHTING", "LIGHT ZONES", "LIGHT EFFECTS", "EFFECT KIND",
                                              "EFFECT SPEED", "BRIGHTNESS %", "CORRIDOR LIGHT" };
        static const char *const items[] = { "GUN PICKUPS", "AMMO", "HEALTH PACKS", "ARMOUR", "POWER-UPS",
                                             "ITEM PLACES" };
        size_t k;
        for (k = 0; k < sizeof lights / sizeof lights[0]; k++)
            xbox_vr_page_advanced(2, "LIGHTS", lights[k]);
        for (k = 0; k < sizeof items / sizeof items[0]; k++)
            xbox_vr_page_advanced(2, "ITEMS", items[k]);
    }
    ts2_maplist_menu();
    ts2_mapgen_help();
}

#define TS2_MG8(a) (*(volatile uint8_t *)((uintptr_t)(uint32_t)(a) + g_xbox_mem_offset))
#define MG_TILES 100                    /* at most, a map */
#define MG_TRIES 64                     /* layouts tried for one with a way back from everywhere */
#define MG_GRID0 (-10)                  /* the grid: cells -10..9 across and down */
#define MG_GRIDN 20
#define MG_LEVELS 6
#define MG_SPOTS 48                     /* the item spots a tile type has, at most */
#define MG_OPEN 1024                    /* open doorways looked at, at most */

typedef struct {
    int w, d, lv, nd;
    uint32_t file, cost[4];
    int door[16][5];                    /* side 1-4, x, z, floor (signed), width */
} MgDef;
/* A placed tile; reach is the walkable group of it that the map reaches. */
typedef struct { int type, x, z, l, rot, reach; } MgTile;
/* A doorway where it lies: its side, floor, the line it is on (z for north
 * and south, x for east and west), its first cell along it, its width, and
 * its tile and index there. */
typedef struct { int side, lvl, line, start, wid, ti, k; } MgDoor;

static MgDef g_mg_def[30][4];
#define MG_PADS 256
#define MG_NODES (MG_PADS + 16)        /* a tile type's walking graph: its pads, then its doorways */
#define MG_EDGES 2048
static int g_mg_group[30][16];          /* each doorway's walkable group; -1 none */
static int g_mg_npad[30], g_mg_nnode[30], g_mg_ne[30];
static int16_t g_mg_scc[30][MG_NODES];  /* each node's group (strongly connected) */
static uint8_t g_mg_closed[30][MG_NODES];   /* a group with no drop out of it */
static int16_t g_mg_ef[30][MG_EDGES], g_mg_et[30][MG_EDGES];   /* the edges: from, to */
static int g_mg_nspot[30];
static uint32_t g_mg_spot[30][MG_SPOTS];
static int g_mg_spot_group[30][MG_SPOTS];
static int16_t g_mg_spot_pad[30][MG_SPOTS];     /* the pad a spot is by; -1 none */
/* Each pad as the level will have it (ts2_mg_walk_check): where it is in its
 * tile type, its angle, the doorways the game's table (k_ts2_mapgen.door_pads)
 * ties it across (bits; 0 none), and whether the game's bots may drop onto it. */
static float g_mg_pxyz[30][MG_PADS][3], g_mg_pang[30][MG_PADS];
static uint16_t g_mg_pdoor[30][MG_PADS];
static uint8_t g_mg_pdrop[30][MG_PADS];
static uint8_t g_mg_walk_ok[MG_TILES][MG_PADS]; /* the last check: walkable to and back */
static uint8_t g_mg_walk_home[MG_TILES][MG_PADS];   /* the last check: a way back from it */
static int g_mg_walk_known;
static uint32_t g_mg_rng;

static struct {
    MgTile t[MG_TILES];
    int n, floors;
    int8_t occ[MG_GRIDN][MG_GRIDN][MG_LEVELS];
    uint16_t owner[1 << 16];            /* by doorway (ts2_mg_key): its tile * 16 + index + 1 */
    uint32_t sum[4];
    uint8_t seen[30], pal[30];
    int small[16][2];                   /* a 1x1 tile with these open sides: type, turn */
    uint32_t reserve;                   /* the meter's last sum kept for the items */
    /* MIRRORED (ts2_mg_mirror): half laid out on cells x >= 0 (half set),
     * then each tile's twin turned half round about the point (0, seam / 2)
     * on the line x = 0; nhalf the tiles laid out, their twins after them
     * in the same order. third: each tile's fourth cost over three, summed
     * (what the twins will add to the meter's last sum). */
    int half, seam, seam_set, nhalf;
    uint32_t third;
} g_ml;

enum { MG_MIXED, MG_CORRIDORS, MG_OPENAREAS, MG_MAZE, MG_ROOMS };
static const int k_mg_opp[5] = { 0, 3, 4, 1, 2 };
static const int k_mg_out[5][2] = { { 0, 0 }, { 0, -1 }, { 1, 0 }, { 0, 1 }, { -1, 0 } };
/* The tile types by what they are for (texts 1819 + type name them). */
static const int k_mg_small[4] = { 2, 1, 9, 17 };      /* 1x1: straight, corner, T, cross */
static const int k_mg_corridor[2] = { 2, 0 };          /* straight: one cell, two */
static const int k_mg_rooms[4] = { 3, 4, 28, 6 };      /* small, T, double-height, big */
static const int k_mg_large[11] = { 12, 16, 20, 22, 23, 24, 21, 26, 13, 11, 25 };  /* 3x3 areas */
static const int k_mg_adapters[3] = { 18, 10, 15 };    /* a door to a wide opening */

static uint32_t ts2_mg_rand(uint32_t n)
{
    uint32_t x = g_mg_rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    g_mg_rng = x ? x : 0x9E3779B9u;
    return n ? g_mg_rng % n : 0u;
}
static float ts2_mg_unit(void) { return (float)ts2_mg_rand(1u << 24) / 16777216.0f; }
static int ts2_mg_int(int a, int b) { return a + (int)ts2_mg_rand((uint32_t)(b - a + 1)); }
static float ts2_mg_between(float a, float b) { return a + (b - a) * ts2_mg_unit(); }

/* One of n, by weight. */
static int ts2_mg_pick(const float *w, int n)
{
    float sum = 0.0f, at;
    int i;

    for (i = 0; i < n; i++)
        sum += w[i];
    at = ts2_mg_unit() * sum;
    for (i = 0; i < n - 1; i++) {
        if (at < w[i])
            return i;
        at -= w[i];
    }
    return n - 1;
}

/* A quarter turn clockwise: north to east, width and depth swapped. */
static void ts2_mg_rotate(const MgDef *s, MgDef *o)
{
    int k, w = s->w, d = s->d;

    *o = *s;
    o->w = d;
    o->d = w;
    for (k = 0; k < s->nd; k++) {
        int side = s->door[k][0], x = s->door[k][1], z = s->door[k][2], wid = s->door[k][4];
        int *n = o->door[k];
        switch (side) {
        case 1: n[0] = 2; n[1] = d; n[2] = x; break;
        case 2: n[0] = 3; n[1] = d - 1 - z - (wid - 1); n[2] = w; break;
        case 3: n[0] = 4; n[1] = 0; n[2] = x; break;
        case 4: n[0] = 1; n[1] = d - 1 - z - (wid - 1); n[2] = 0; break;
        }
    }
}

/* The catalogue, from the game's memory, and every tile's turns. */
static int ts2_mg_defs(void)
{
    uint32_t t, k, a;

    if (!ts2_vr_ok(k_ts2_mapgen.tiles, 30 * 0x98))
        return 0;
    for (t = 0; t < 30; t++) {
        MgDef *d = &g_mg_def[t][0];
        a = k_ts2_mapgen.tiles + 0x98u * t;
        d->w = (int)TS2_MEM32(a);
        d->d = (int)TS2_MEM32(a + 4);
        d->lv = (int)TS2_MEM32(a + 8);
        d->file = TS2_MEM32(a + 0x2C);
        for (k = 0; k < 4; k++)
            d->cost[k] = TS2_MEM32(a + 0x30 + 4 * k);
        d->nd = (int)TS2_MEM32(a + 0x40);
        if (d->nd > 16)
            d->nd = 16;
        if (d->w < 1 || d->w > 9 || d->d < 1 || d->d > 9 || d->lv < 1 || d->lv > 4)
            return 0;
        for (k = 0; k < (uint32_t)d->nd; k++) {
            d->door[k][0] = TS2_MG8(a + 0x44 + 5 * k);
            d->door[k][1] = TS2_MG8(a + 0x45 + 5 * k);
            d->door[k][2] = TS2_MG8(a + 0x46 + 5 * k);
            d->door[k][3] = (int8_t)TS2_MG8(a + 0x47 + 5 * k);
            d->door[k][4] = TS2_MG8(a + 0x48 + 5 * k);
        }
        for (k = 1; k < 4; k++)
            ts2_mg_rotate(&g_mg_def[t][k - 1], &g_mg_def[t][k]);
    }
    return 1;
}

/* ---- the disc's paks ---- */
typedef struct {
    FILE *f;
    uint8_t *dir, *names;
    uint32_t count, p8;
} MgPak;

static void ts2_mg_pak_close(MgPak *p)
{
    if (p->f)
        fclose(p->f);
    free(p->dir);
    free(p->names);
    memset(p, 0, sizeof *p);
}

static uint32_t ts2_mg_le32(const uint8_t *b) { return b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24; }

static float ts2_mg_lef(const uint8_t *b)
{
    uint32_t u = ts2_mg_le32(b);
    float f;
    memcpy(&f, &u, 4);
    return f;
}

/* A pak's directory (P8CK: 12-byte entries and a block of names; P4CK:
 * 60-byte entries with the name in them; tools/ts2pak.py). */
static int ts2_mg_pak_open(MgPak *p, const char *path)
{
    uint8_t h[20];
    uint32_t dir_off, dir_len, names_off = 0, names_len = 0;

    memset(p, 0, sizeof *p);
    if (!(p->f = xbox_guest_fopen(path, "rb")) || fread(h, 1, 20, p->f) != 20)
        goto fail;
    dir_off = ts2_mg_le32(h + 4);
    if (!memcmp(h, "P8CK", 4)) {
        p->p8 = 1;
        p->count = ts2_mg_le32(h + 8);
        names_off = ts2_mg_le32(h + 12);
        names_len = ts2_mg_le32(h + 16);
        dir_len = 12 * p->count;
    } else if (!memcmp(h, "P4CK", 4)) {
        dir_len = ts2_mg_le32(h + 8);
        p->count = dir_len / 60;
    } else
        goto fail;
    if (p->count > 20000 || names_len > (1u << 22))
        goto fail;
    if (!(p->dir = (uint8_t *)malloc(dir_len + 1)) || fseek(p->f, (long)dir_off, SEEK_SET) ||
        fread(p->dir, 1, dir_len, p->f) != dir_len)
        goto fail;
    if (p->p8 && (!(p->names = (uint8_t *)malloc(names_len + 1)) ||
                  fseek(p->f, (long)names_off, SEEK_SET) ||
                  fread(p->names, 1, names_len, p->f) != names_len))
        goto fail;
    if (p->p8)
        p->names[names_len] = 0;
    return 1;
fail:
    fprintf(stderr, "[TS2] MapMaker randomizer: %s could not be read\n", path);
    ts2_mg_pak_close(p);
    return 0;
}

static int ts2_mg_same_name(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        int x = *a == '\\' ? '/' : (*a >= 'A' && *a <= 'Z') ? *a + 32 : *a;
        int y = *b == '\\' ? '/' : (*b >= 'A' && *b <= 'Z') ? *b + 32 : *b;
        if (x != y)
            return 0;
    }
    return !*a && !*b;
}

/* One file out of an open pak, malloc'd; NULL if it has none of that name. */
static uint8_t *ts2_mg_pak_get(MgPak *p, const char *name, uint32_t *size)
{
    uint32_t i, pos, len;
    uint8_t *out;

    for (i = 0; i < p->count; i++) {
        char nm[49];
        if (p->p8) {
            const uint8_t *e = p->dir + 12 * i;
            const char *s = (const char *)p->names + ts2_mg_le32(e);
            if (!ts2_mg_same_name(s, name))
                continue;
            len = ts2_mg_le32(e + 4);
            pos = ts2_mg_le32(e + 8);
        } else {
            const uint8_t *e = p->dir + 60 * i;
            memcpy(nm, e, 48);
            nm[48] = 0;
            if (!ts2_mg_same_name(nm, name))
                continue;
            pos = ts2_mg_le32(e + 48);
            len = ts2_mg_le32(e + 52);
        }
        if (len > (1u << 22) || !(out = (uint8_t *)malloc(len ? len : 1)))
            return NULL;
        if (fseek(p->f, (long)pos, SEEK_SET) || fread(out, 1, len, p->f) != len) {
            free(out);
            return NULL;
        }
        *size = len;
        return out;
    }
    return NULL;
}

/* A tile type's pad file (the tile set's): its navigation pads (8 words:
 * id, kind, ..., x, y, z in units, 6 a cell and 5 a floor), the links
 * between them (5 words: flags, from, to, ...; flags 0x10002 a drop,
 * walked from -> to only, always down a floor or more; 0x10000 both ways)
 * and its item spots (8 words: id 9001 and up, 0x801, the pad it stands
 * by, ...). Its walking graph: the pads, then a node for each doorway
 * joined both ways to the pads by it; groups one can go round both ways
 * (strongly connected, Kosaraju), a doorway with no pad by it -1 (a drop or
 * a wall); a group with no drop out of it is "closed", and a tile is only
 * entered by a closed group, so nothing in it can be fallen into and not
 * left (a dead end with no exit is a soft lock). Each spot keeps its pad's
 * group, so items go only where one can walk; the edges are kept for the
 * whole map's check. */
static void ts2_mg_pad_info(int t, const uint8_t *pad, uint32_t size)
{
    static uint32_t ids[MG_PADS];
    static int16_t off[MG_NODES + 1], adj[MG_EDGES], roff[MG_NODES + 1], radj[MG_EDGES];
    static int order[MG_NODES], stack[MG_NODES], at[MG_NODES], fill[MG_NODES + 1];
    static uint8_t seen[MG_NODES];
    int16_t *ef = g_mg_ef[t], *et = g_mg_et[t], *scc = g_mg_scc[t];
    int nnear[16], k, j, np, nn, ne = 0, no = 0, sp, c, s, i;
    uint32_t nw = size / 4, n, nl, o, li, ns;
    const MgDef *df = &g_mg_def[t][0];

    for (k = 0; k < 16; k++)
        g_mg_group[t][k] = -1;
    g_mg_nspot[t] = 0;
    g_mg_npad[t] = g_mg_nnode[t] = g_mg_ne[t] = 0;
    if (nw < 3)
        return;
    n = ts2_mg_le32(pad + 4);
    nl = ts2_mg_le32(pad + 8);
    if (n > 4096 || nl > 8192 || 3 + 8 * n + 5 * nl > nw)
        return;
    np = n < MG_PADS ? (int)n : MG_PADS;
    nn = np + df->nd;
    for (k = 0; k < np; k++) {
        const uint8_t *p = pad + 4 * (3 + 8 * k + 3);
        ids[k] = ts2_mg_le32(pad + 4 * (3 + 8 * k));
        g_mg_pxyz[t][k][0] = ts2_mg_lef(p);
        g_mg_pxyz[t][k][1] = ts2_mg_lef(p + 4);
        g_mg_pxyz[t][k][2] = ts2_mg_lef(p + 8);
        g_mg_pang[t][k] = ts2_mg_lef(p + 12);
        g_mg_pdoor[t][k] = 0;
        g_mg_pdrop[t][k] = 0;
    }
    /* The game's doorway pads of this type (sub_0012E440 reads the table as
     * the level loads): entries of a pad id (int16), the doorways it serves
     * (uint16 bits) and a drop-target flag (int32), ended by an id <= 0. */
    if (k_ts2_mapgen.door_pads && ts2_vr_ok(k_ts2_mapgen.door_pads + 4u * (uint32_t)t, 4)) {
        uint32_t tab = TS2_MEM32(k_ts2_mapgen.door_pads + 4u * (uint32_t)t), e;
        for (e = 0; tab && e < 64 && ts2_vr_ok(tab + 8u * e, 8); e++) {
            uint32_t w0 = TS2_MEM32(tab + 8u * e);
            int id = (int16_t)(w0 & 0xFFFFu);
            if (id <= 0)
                break;
            for (k = 0; k < np; k++)
                if (ids[k] == (uint32_t)id) {
                    g_mg_pdoor[t][k] = (uint16_t)(w0 >> 16);
                    g_mg_pdrop[t][k] = TS2_MEM32(tab + 8u * e + 4u) != 0;
                    break;
                }
        }
    }
#define MG_EDGE(a, b) do { if (ne < MG_EDGES) { ef[ne] = (int16_t)(a); et[ne++] = (int16_t)(b); } } while (0)
    for (li = 0; li < nl; li++) {
        uint32_t flags = ts2_mg_le32(pad + 4 * (3 + 8 * n + 5 * li));
        uint32_t from = ts2_mg_le32(pad + 4 * (3 + 8 * n + 5 * li + 1));
        uint32_t to = ts2_mg_le32(pad + 4 * (3 + 8 * n + 5 * li + 2));
        int a = -1, b = -1;
        for (k = 0; k < np; k++) {
            if (ids[k] == from) a = k;
            if (ids[k] == to) b = k;
        }
        if (a < 0 || b < 0)
            continue;
        MG_EDGE(a, b);
        if (!(flags & 2))
            MG_EDGE(b, a);              /* a drop goes one way */
    }
    for (k = 0; k < df->nd; k++) {
        const int *d = df->door[k];
        float px, pz, py = 5.0f * (float)d[3], w3 = 3.0f * (float)d[4];
        if (d[0] == 1 || d[0] == 3) {
            px = 6.0f * (float)d[1] + w3;
            pz = 6.0f * (float)d[2];
        } else {
            px = 6.0f * (float)d[1];
            pz = 6.0f * (float)d[2] + w3;
        }
        nnear[k] = 0;
        for (j = 0; j < np; j++) {
            const uint8_t *p = pad + 4 * (3 + 8 * j + 3);
            float x = ts2_mg_lef(p), y = ts2_mg_lef(p + 4), z = ts2_mg_lef(p + 8);
            int by = fabsf(y - py) <= 2.5f &&
                     (d[0] == 1 || d[0] == 3 ? fabsf(x - px) <= w3 && fabsf(z - pz) <= 2.5f
                                             : fabsf(z - pz) <= w3 && fabsf(x - px) <= 2.5f);
            if (by) {
                MG_EDGE(np + k, j);
                MG_EDGE(j, np + k);
                nnear[k]++;
            }
        }
    }
#undef MG_EDGE
    /* The groups: finishing order forwards, then components backwards. */
    memset(fill, 0, sizeof fill);
    for (i = 0; i < ne; i++)
        fill[ef[i] + 1]++;
    for (i = 0; i < nn; i++)
        fill[i + 1] += fill[i];
    for (i = 0; i <= nn; i++)
        off[i] = (int16_t)fill[i];
    for (i = 0; i < ne; i++)
        adj[fill[ef[i]]++] = et[i];
    memset(fill, 0, sizeof fill);
    for (i = 0; i < ne; i++)
        fill[et[i] + 1]++;
    for (i = 0; i < nn; i++)
        fill[i + 1] += fill[i];
    for (i = 0; i <= nn; i++)
        roff[i] = (int16_t)fill[i];
    for (i = 0; i < ne; i++)
        radj[fill[et[i]]++] = ef[i];
    memset(seen, 0, sizeof seen);
    for (s = 0; s < nn; s++) {
        if (seen[s])
            continue;
        sp = 0;
        stack[sp++] = s;
        seen[s] = 1;
        at[s] = off[s];
        while (sp) {
            int v = stack[sp - 1];
            if (at[v] < off[v + 1]) {
                int w = adj[at[v]++];
                if (!seen[w]) {
                    seen[w] = 1;
                    at[w] = off[w];
                    stack[sp++] = w;
                }
            } else {
                order[no++] = v;
                sp--;
            }
        }
    }
    for (i = 0; i < nn; i++)
        scc[i] = -1;
    for (c = 0, i = no - 1; i >= 0; i--) {
        if (scc[order[i]] >= 0)
            continue;
        sp = 0;
        stack[sp++] = order[i];
        scc[order[i]] = (int16_t)c;
        while (sp) {
            int v = stack[--sp], e;
            for (e = roff[v]; e < roff[v + 1]; e++)
                if (scc[radj[e]] < 0) {
                    scc[radj[e]] = (int16_t)c;
                    stack[sp++] = radj[e];
                }
        }
        c++;
    }
    for (i = 0; i < c; i++)
        g_mg_closed[t][i] = 1;
    for (i = 0; i < ne; i++)
        if (scc[ef[i]] != scc[et[i]])
            g_mg_closed[t][scc[ef[i]]] = 0;     /* a drop out of that group */
    for (k = 0; k < df->nd; k++)
        g_mg_group[t][k] = nnear[k] ? scc[np + k] : -1;
    g_mg_npad[t] = np;
    g_mg_nnode[t] = nn;
    g_mg_ne[t] = ne;
    o = 3 + 8 * n + 5 * nl;
    if (o >= nw)
        return;
    ns = ts2_mg_le32(pad + 4 * o);
    for (li = 0; li < ns && o + 8 * li + 8 < nw && g_mg_nspot[t] < MG_SPOTS; li++) {
        uint32_t id = ts2_mg_le32(pad + 4 * (o + 1 + 8 * li)), by = ts2_mg_le32(pad + 4 * (o + 3 + 8 * li));
        int g = -1, pk = -1;
        if (id < 9001 || id >= 9100)
            continue;
        for (k = 0; k < np; k++)
            if (ids[k] == by) {
                g = scc[k];
                pk = k;
                break;
            }
        g_mg_spot[t][g_mg_nspot[t]] = id;
        g_mg_spot_pad[t][g_mg_nspot[t]] = (int16_t)pk;
        g_mg_spot_group[t][g_mg_nspot[t]++] = g;
    }
}

/* ---- the layout ---- */
static uint32_t ts2_mg_key(int side, int lvl, int line, int start, int wid)
{
    return (uint32_t)(side - 1) | (uint32_t)(lvl & 7) << 2 | (uint32_t)((line + 16) & 31) << 5 |
           (uint32_t)((start + 16) & 31) << 10 | (uint32_t)(wid == 3) << 15;
}

static int ts2_mg_doors(int ti, MgDoor *out)
{
    const MgTile *tl = &g_ml.t[ti];
    const MgDef *df = &g_mg_def[tl->type][tl->rot];
    int k;

    for (k = 0; k < df->nd; k++) {
        const int *d = df->door[k];
        MgDoor *o = &out[k];
        o->side = d[0];
        o->lvl = tl->l + d[3];
        o->wid = d[4];
        o->ti = ti;
        o->k = k;
        if (d[0] == 1 || d[0] == 3) {
            o->line = tl->z + d[2];
            o->start = tl->x + d[1];
        } else {
            o->line = tl->x + d[1];
            o->start = tl->z + d[2];
        }
    }
    return df->nd;
}

static int ts2_mg_faced(const MgDoor *d)
{
    return g_ml.owner[ts2_mg_key(k_mg_opp[d->side], d->lvl, d->line, d->start, d->wid)] != 0;
}

/* The cells a doorway opens onto, the i-th of its width. */
static void ts2_mg_outside(const MgDoor *d, int i, int *x, int *z)
{
    switch (d->side) {
    case 1: *x = d->start + i; *z = d->line - 1; break;
    case 3: *x = d->start + i; *z = d->line; break;
    case 2: *x = d->line; *z = d->start + i; break;
    default: *x = d->line - 1; *z = d->start + i; break;
    }
}

static int ts2_mg_free(int x, int z, int l)
{
    if (g_ml.half && (x < 0 || (g_ml.seam_set && (z < g_ml.seam - 10 || z > g_ml.seam + 9))))
        return 0;                       /* MIRRORED: the half, and its twin inside the grid */
    return x >= MG_GRID0 && x < MG_GRID0 + MG_GRIDN && z >= MG_GRID0 && z < MG_GRID0 + MG_GRIDN &&
           l >= 0 && l <= g_ml.floors && l < MG_LEVELS && g_ml.occ[x - MG_GRID0][z - MG_GRID0][l] < 0;
}

/* A doorway one can walk through from the rest of the map. */
static int ts2_mg_live(const MgDoor *d)
{
    int g = g_mg_group[g_ml.t[d->ti].type][d->k];
    return g >= 0 && g == g_ml.t[d->ti].reach;
}

static int ts2_mg_extendable(const MgDoor *d)
{
    int i, x, z;

    if (d->lvl < 0 || d->lvl >= g_ml.floors || !ts2_mg_live(d) || ts2_mg_faced(d))
        return 0;
    for (i = 0; i < d->wid; i++) {
        ts2_mg_outside(d, i, &x, &z);
        if (!ts2_mg_free(x, z, d->lvl))
            return 0;
    }
    return 1;
}

/* The doorways that can be built on (width 0: either). */
static int ts2_mg_open(MgDoor *out, int max, int width)
{
    MgDoor dd[16];
    int ti, k, n = 0, nd;

    for (ti = 0; ti < g_ml.n; ti++) {
        nd = ts2_mg_doors(ti, dd);
        for (k = 0; k < nd && n < max; k++)
            if ((!width || dd[k].wid == width) && ts2_mg_extendable(&dd[k]))
                out[n++] = dd[k];
    }
    return n;
}

/* A type with walkable doorways on more than one floor, joined inside. */
static int ts2_mg_climbs(int t)
{
    const MgDef *df = &g_mg_def[t][0];
    int a, b;

    for (a = 0; a < df->nd; a++)
        for (b = 0; b < df->nd; b++)
            if (g_mg_group[t][a] >= 0 && g_mg_group[t][a] == g_mg_group[t][b] &&
                df->door[a][3] != df->door[b][3])
                return 1;
    return 0;
}

/* Under 95% of each of the memory meter's sums with these added, what the
 * items will cost kept free of the last (ts2_mg_item_cost; about 800 with
 * the first set of items, before the game modes' own). */
static int ts2_mg_cost_ok(const int *types, int n)
{
    uint32_t s[4], third = g_ml.third;
    uint8_t seen[30];
    int i, k;

    memcpy(s, g_ml.sum, sizeof s);
    memcpy(seen, g_ml.seen, sizeof seen);
    for (i = 0; i < n; i++) {
        const uint32_t *c = g_mg_def[types[i]][0].cost;
        for (k = 0; k < 3; k++)
            s[k] += c[k];
        s[3] += seen[types[i]] ? c[3] / 3 : c[3];
        third += c[3] / 3;
        seen[types[i]] = 1;
    }
    if (g_ml.half)                      /* MIRRORED: the twins too, each a type already placed */
        return 2 * s[0] <= 2280 && 2 * s[1] <= 4180 && 2 * s[2] <= 190 &&
               s[3] + third + g_ml.reserve <= 3325;
    return s[0] <= 2280 && s[1] <= 4180 && s[2] <= 190 && s[3] + g_ml.reserve <= 3325;
}

static int ts2_mg_fits(int t, int x, int z, int l, int r)
{
    const MgDef *df = &g_mg_def[t][r];
    int i, j, k;

    if (l < 0 || l + df->lv - 1 > g_ml.floors || g_ml.n >= MG_TILES)
        return 0;
    for (i = 0; i < df->w; i++)
        for (j = 0; j < df->d; j++)
            for (k = 0; k < df->lv; k++)
                if (!ts2_mg_free(x + i, z + j, l + k))
                    return 0;
    return 1;
}

/* The group a tile is reached in: its entry doorway's, or (entry -1: the
 * first tile, a maze or loop cell) its biggest group with no drop out. */
static int ts2_mg_entry_group(int t, int entry)
{
    const MgDef *df = &g_mg_def[t][0];
    int best = -1, most = 0, i, j;

    if (entry >= 0)
        return g_mg_group[t][entry];
    for (i = 0; i < df->nd; i++) {
        int c = 0, g = g_mg_group[t][i];
        if (g < 0 || !g_mg_closed[t][g])
            continue;
        for (j = 0; j < df->nd; j++)
            c += g_mg_group[t][j] == g;
        if (c > most) {
            most = c;
            best = g;
        }
    }
    return best;
}

/* Every doorway a tile placed here would meet joins two doorways walkable
 * from the map (each in its tile's reached group), so no join opens a way
 * into a part of a tile that cannot be walked back out of. */
static int ts2_mg_joins_ok(int t, int x, int z, int l, int r, int reach)
{
    const MgDef *df = &g_mg_def[t][r];
    int k;

    for (k = 0; k < df->nd; k++) {
        const int *d = df->door[k];
        int line, start, w, oti, ok, mine, theirs;
        if (d[0] == 1 || d[0] == 3) {
            line = z + d[2];
            start = x + d[1];
        } else {
            line = x + d[1];
            start = z + d[2];
        }
        w = g_ml.owner[ts2_mg_key(k_mg_opp[d[0]], l + d[3], line, start, d[4])];
        if (!w)
            continue;
        oti = (w - 1) / 16;
        ok = (w - 1) % 16;
        mine = g_mg_group[t][k];
        theirs = g_mg_group[g_ml.t[oti].type][ok];
        if (mine < 0 || mine != reach || theirs < 0 || theirs != g_ml.t[oti].reach)
            return 0;
    }
    return 1;
}

/* A tile placed; entry the doorway it was joined by, or -1. */
static int ts2_mg_add(int t, int x, int z, int l, int r, int entry)
{
    const MgDef *df = &g_mg_def[t][r];
    MgDoor dd[16];
    int ti, i, j, k, nd;

    if (g_ml.n >= MG_TILES)
        return -1;                      /* full (the callers ask first; never past the array) */
    ti = g_ml.n++;
    g_ml.t[ti].type = t;
    g_ml.t[ti].x = x;
    g_ml.t[ti].z = z;
    g_ml.t[ti].l = l;
    g_ml.t[ti].rot = r;
    g_ml.t[ti].reach = ts2_mg_entry_group(t, entry);
    for (i = 0; i < df->w; i++)
        for (j = 0; j < df->d; j++)
            for (k = 0; k < df->lv; k++)
                if (l + k < MG_LEVELS)
                    g_ml.occ[x + i - MG_GRID0][z + j - MG_GRID0][l + k] = (int8_t)ti;
    nd = ts2_mg_doors(ti, dd);
    for (i = 0; i < nd; i++) {
        uint32_t key = ts2_mg_key(dd[i].side, dd[i].lvl, dd[i].line, dd[i].start, dd[i].wid);
        if (!g_ml.owner[key])
            g_ml.owner[key] = (uint16_t)(ti * 16 + i + 1);
    }
    for (k = 0; k < 3; k++)
        g_ml.sum[k] += df->cost[k];
    g_ml.sum[3] += g_ml.seen[t] ? df->cost[3] / 3 : df->cost[3];
    g_ml.third += df->cost[3] / 3;
    g_ml.seen[t] = 1;
    return ti;
}

/* Tile t turned r, its doorway j joined to the open doorway D. */
static int ts2_mg_place(int t, int r, int j, const MgDoor *D)
{
    const int *dd = g_mg_def[t][r].door[j];
    int x, z, l;

    if (dd[0] != k_mg_opp[D->side] || dd[4] != D->wid || g_mg_group[t][j] < 0 ||
        !g_mg_closed[t][g_mg_group[t][j]])
        return -1;                      /* entered there, one could fall where there is no way back */
    if (dd[0] == 1 || dd[0] == 3) {
        z = D->line - dd[2];
        x = D->start - dd[1];
    } else {
        x = D->line - dd[1];
        z = D->start - dd[2];
    }
    l = D->lvl - dd[3];
    if (!ts2_mg_fits(t, x, z, l, r) || !ts2_mg_cost_ok(&t, 1) ||
        !ts2_mg_joins_ok(t, x, z, l, r, g_mg_group[t][j]))
        return -1;
    return ts2_mg_add(t, x, z, l, r, j);
}

/* One of these types (those in the palette) joined to D, any way it goes:
 * its tile, the doorway used in *jout; -1 if none fits. */
static int ts2_mg_attach(const int *types, int ntypes, const MgDoor *D, int *jout)
{
    static int cand[1024][3];
    int nc = 0, i, r, j;

    for (i = 0; i < ntypes; i++) {
        int t = types[i];
        if (!g_ml.pal[t])
            continue;
        for (r = 0; r < 4; r++)
            for (j = 0; j < g_mg_def[t][r].nd && nc < 1024; j++)
                if (g_mg_def[t][r].door[j][0] == k_mg_opp[D->side] && g_mg_def[t][r].door[j][4] == D->wid) {
                    cand[nc][0] = t;
                    cand[nc][1] = r;
                    cand[nc++][2] = j;
                }
    }
    for (i = nc - 1; i > 0; i--) {
        int k = (int)ts2_mg_rand((uint32_t)i + 1), a[3];
        memcpy(a, cand[i], sizeof a);
        memcpy(cand[i], cand[k], sizeof a);
        memcpy(cand[k], a, sizeof a);
    }
    for (i = 0; i < nc; i++) {
        int ti = ts2_mg_place(cand[i][0], cand[i][1], cand[i][2], D);
        if (ti >= 0) {
            *jout = cand[i][2];
            return ti;
        }
    }
    return -1;
}

/* The new tile's other doorways that can be built on. */
static int ts2_mg_onward(int ti, int j, MgDoor *out)
{
    MgDoor dd[16];
    int k, n = 0, nd = ts2_mg_doors(ti, dd);

    for (k = 0; k < nd; k++)
        if (k != j && ts2_mg_extendable(&dd[k]))
            out[n++] = dd[k];
    return n;
}

/* D as a door: a wide opening gets an adapter first. */
static int ts2_mg_narrow(const MgDoor *D, MgDoor *out)
{
    MgDoor nx[16];
    int ti, j, n, k, m = 0, keep[16];

    if (D->wid == 1) {
        *out = *D;
        return 1;
    }
    if ((ti = ts2_mg_attach(k_mg_adapters, 3, D, &j)) < 0)
        return 0;
    n = ts2_mg_onward(ti, j, nx);
    for (k = 0; k < n; k++)
        if (nx[k].wid == 1)
            keep[m++] = k;
    if (!m)
        return 0;
    *out = nx[keep[ts2_mg_rand((uint32_t)m)]];
    return 1;
}

/* A corridor that runs on, turning (twist), branching (branch) and now and
 * then going up or down a ramp. */
static int ts2_mg_corridor(const MgDoor *D, int length, float twist, float branch)
{
    static const int ramp[1] = { 14 }, junc[2] = { 9, 17 }, corner[1] = { 1 }, any[3] = { 2, 1, 0 };
    static const float k_ramp[3] = { 0.03f, 0.08f, 0.16f };     /* CLIMBING: rare, normal, often */
    float rp = k_ramp[g_mo.climb];
    MgDoor cur, nx[16];
    int n = 0, ti, j, m, k, same[16], ns;

    if (!ts2_mg_narrow(D, &cur))
        return 0;
    while (n < length) {
        float u = ts2_mg_unit();
        if (g_ml.floors > 1 && u < rp)
            ti = ts2_mg_attach(ramp, 1, &cur, &j);
        else if (u < rp + branch)
            ti = ts2_mg_attach(junc, 2, &cur, &j);
        else if (u < rp + branch + twist)
            ti = ts2_mg_attach(corner, 1, &cur, &j);
        else
            ti = ts2_mg_attach(k_mg_corridor, 2, &cur, &j);
        if (ti < 0)
            ti = ts2_mg_attach(any, 3, &cur, &j);
        if (ti < 0)
            break;
        n++;
        if (!(m = ts2_mg_onward(ti, j, nx)))
            break;
        ns = 0;
        if (g_ml.t[ti].type != 14)
            for (k = 0; k < m; k++)
                if (nx[k].lvl == cur.lvl)
                    same[ns++] = k;
        cur = ns ? nx[same[ts2_mg_rand((uint32_t)ns)]] : nx[ts2_mg_rand((uint32_t)m)];
    }
    return n;
}

static int ts2_mg_room(const MgDoor *D)
{
    static const int rooms[5] = { 3, 4, 28, 6, 5 };
    MgDoor cur;
    int j;

    if (!ts2_mg_narrow(D, &cur))
        return 0;
    return ts2_mg_attach(rooms, g_ml.floors > 1 ? 5 : 4, &cur, &j) >= 0;
}

/* An open area: a big tile, and up to three more joined to its openings. */
static int ts2_mg_area(const MgDoor *D)
{
    static int types[12];
    MgDoor cur = *D, nx[16], wide[64];
    int ti, j, m, k, n, part[4], np, g, nw, nt = 11;

    memcpy(types, k_mg_large, sizeof k_mg_large);
    if (g_ml.floors > 1)
        types[nt++] = 7;
    if (D->wid == 1) {
        int keep[16], nk = 0;
        if ((ti = ts2_mg_attach(k_mg_adapters, 3, D, &j)) < 0)
            return 0;
        m = ts2_mg_onward(ti, j, nx);
        for (k = 0; k < m; k++)
            if (nx[k].wid == 3)
                keep[nk++] = k;
        if (!nk)
            return 1;
        cur = nx[keep[ts2_mg_rand((uint32_t)nk)]];
    }
    if ((ti = ts2_mg_attach(types, nt, &cur, &j)) < 0)
        return 0;
    n = 1;
    part[0] = ti;
    np = 1;
    for (g = ts2_mg_int(0, 3); g > 0 && np < 4; g--) {
        MgDoor dd[16];
        nw = 0;
        for (k = 0; k < np; k++) {
            int nd = ts2_mg_doors(part[k], dd), i;
            for (i = 0; i < nd && nw < 64; i++)
                if (dd[i].wid == 3 && dd[i].lvl == cur.lvl && ts2_mg_extendable(&dd[i]))
                    wide[nw++] = dd[i];
        }
        if (!nw)
            break;
        if ((ti = ts2_mg_attach(k_mg_large, 11, &wide[ts2_mg_rand((uint32_t)nw)], &j)) >= 0) {
            part[np++] = ti;
            n++;
        }
    }
    return n;
}

/* Up or down: a tile whose floors are joined inside, then a corridor on
 * from its other floor. */
static int ts2_mg_stairs(const MgDoor *D)
{
    int ups[30], nu = 0, t, ti, j, m, k, keep[16], nk = 0;
    MgDoor cur = *D, nx[16];

    if (g_ml.floors < 2)
        return 0;
    for (t = 0; t < 30; t++)
        if (g_ml.pal[t] && ts2_mg_climbs(t))
            ups[nu++] = t;
    ti = ts2_mg_attach(ups, nu, &cur, &j);
    if (ti < 0 && D->wid == 3 && ts2_mg_narrow(D, &cur))
        ti = ts2_mg_attach(ups, nu, &cur, &j);
    if (ti < 0)
        return 0;
    m = ts2_mg_onward(ti, j, nx);
    for (k = 0; k < m; k++)
        if (nx[k].lvl != cur.lvl)
            keep[nk++] = k;
    if (!nk)
        return 1;
    return 1 + ts2_mg_corridor(&nx[keep[ts2_mg_rand((uint32_t)nk)]], ts2_mg_int(1, 4), 0.3f, 0.15f);
}

static int ts2_mg_bits(int m) { return (m & 1) + (m >> 1 & 1) + (m >> 2 & 1) + (m >> 3 & 1); }

/* Single cells, all of them the 1x1 pieces, with these open sides. */
static int ts2_mg_cells(const int (*cell)[2], const int *opn, int n, int l)
{
    int types[64], i;

    /* Only as many as the map has room for (a maze or a loop's cells on a
     * big map ran past MG_TILES, over the count and the grid after the
     * tiles, leaving a broken map). */
    if (n > 64 || g_ml.n + n > MG_TILES)
        return 0;
    for (i = 0; i < n; i++) {
        int m = opn[i];
        if (ts2_mg_bits(m) == 1) {
            int s = m & 1 ? 1 : m & 2 ? 2 : m & 4 ? 3 : 4;
            m |= 1 << (k_mg_opp[s] - 1);        /* a straight, its end shut */
        }
        if (g_ml.small[m][0] < 0)
            return 0;
        types[i] = g_ml.small[m][0];
    }
    if (!ts2_mg_cost_ok(types, n))
        return 0;
    for (i = 0; i < n; i++) {
        int m = opn[i];
        if (ts2_mg_bits(m) == 1) {
            int s = m & 1 ? 1 : m & 2 ? 2 : m & 4 ? 3 : 4;
            m |= 1 << (k_mg_opp[s] - 1);
        }
        if (!ts2_mg_joins_ok(g_ml.small[m][0], cell[i][0], cell[i][1], l, g_ml.small[m][1],
                             ts2_mg_entry_group(g_ml.small[m][0], -1)))
            return 0;
    }
    for (i = 0; i < n; i++) {
        int m = opn[i];
        if (ts2_mg_bits(m) == 1) {
            int s = m & 1 ? 1 : m & 2 ? 2 : m & 4 ? 3 : 4;
            m |= 1 << (k_mg_opp[s] - 1);
        }
        ts2_mg_add(g_ml.small[m][0], cell[i][0], cell[i][1], l, g_ml.small[m][1], -1);
    }
    return n;
}

/* A maze: a block of single cells off D, a randomized depth-first tree with
 * some dead ends opened (braid: loops), one to three ways out. */
static int ts2_mg_maze(const MgDoor *D, float braid, int room)
{
    MgDoor cur;
    int ox, oz, l, dx, dz, W, H, tries, x0 = 0, z0 = 0, a, i, k, n, ok = 0;
    int cell[30][2], opn[30], stack[30], sp, seen[30], edge[120][2], ne = 0, out;

    if (!ts2_mg_narrow(D, &cur))
        return 0;
    ts2_mg_outside(&cur, 0, &ox, &oz);
    l = cur.lvl;
    dx = k_mg_out[cur.side][0];
    dz = k_mg_out[cur.side][1];
    W = ts2_mg_int(3, 6);
    H = ts2_mg_int(3, 5);
    if (room < 9)
        room = 9;
    while (W * H > room && W > 3)
        W--;
    while (W * H > room && H > 3)
        H--;
    for (tries = 0; tries < 8 && !ok; tries++) {
        a = (int)ts2_mg_rand((uint32_t)(dz ? W : H));
        if (dz) {
            x0 = ox - a;
            z0 = dz < 0 ? oz - H + 1 : oz;
        } else {
            z0 = oz - a;
            x0 = dx < 0 ? ox - W + 1 : ox;
        }
        ok = 1;
        for (i = 0; i < W * H && ok; i++)
            ok = ts2_mg_free(x0 + i % W, z0 + i / W, l);
    }
    if (!ok)
        return 0;
    n = W * H;
    for (i = 0; i < n; i++) {
        cell[i][0] = x0 + i % W;
        cell[i][1] = z0 + i / W;
        opn[i] = 0;
        seen[i] = 0;
    }
#define MG_AT(x, z) ((x) >= x0 && (x) < x0 + W && (z) >= z0 && (z) < z0 + H ? ((x) - x0) + ((z) - z0) * W : -1)
    sp = 0;
    stack[sp++] = MG_AT(ox, oz);
    seen[stack[0]] = 1;
    while (sp) {
        int c = stack[sp - 1], nb[4], ns[4], m = 0, s;
        for (s = 1; s <= 4; s++) {
            int q = MG_AT(cell[c][0] + k_mg_out[s][0], cell[c][1] + k_mg_out[s][1]);
            if (q >= 0 && !seen[q]) {
                nb[m] = q;
                ns[m++] = s;
            }
        }
        if (!m) {
            sp--;
            continue;
        }
        k = (int)ts2_mg_rand((uint32_t)m);
        opn[c] |= 1 << (ns[k] - 1);
        opn[nb[k]] |= 1 << (k_mg_opp[ns[k]] - 1);
        seen[nb[k]] = 1;
        stack[sp++] = nb[k];
    }
    for (i = 0; i < n; i++) {
        /* some dead ends opened into a neighbour: loops in the maze */
        int nb[4], ns[4], m = 0, s;
        if (ts2_mg_bits(opn[i]) != 1 || ts2_mg_unit() >= braid)
            continue;
        for (s = 1; s <= 4; s++) {
            int q = MG_AT(cell[i][0] + k_mg_out[s][0], cell[i][1] + k_mg_out[s][1]);
            if (q >= 0 && !(opn[i] & 1 << (s - 1))) {
                nb[m] = q;
                ns[m++] = s;
            }
        }
        if (m) {
            k = (int)ts2_mg_rand((uint32_t)m);
            opn[i] |= 1 << (ns[k] - 1);
            opn[nb[k]] |= 1 << (k_mg_opp[ns[k]] - 1);
        }
    }
    opn[MG_AT(ox, oz)] |= 1 << (k_mg_opp[cur.side] - 1);
    for (i = 0; i < n; i++) {
        int s;
        if (i == MG_AT(ox, oz))
            continue;
        for (s = 1; s <= 4 && ne < 120; s++)
            if (MG_AT(cell[i][0] + k_mg_out[s][0], cell[i][1] + k_mg_out[s][1]) < 0) {
                edge[ne][0] = i;
                edge[ne++][1] = s;
            }
    }
#undef MG_AT
    for (out = ts2_mg_int(1, 3); out > 0 && ne > 0; out--) {
        k = (int)ts2_mg_rand((uint32_t)ne);
        opn[edge[k][0]] |= 1 << (edge[k][1] - 1);  /* a way out, to build on */
        edge[k][0] = edge[ne - 1][0];
        edge[k][1] = edge[--ne][1];
    }
    return ts2_mg_cells((const int (*)[2])cell, opn, n, l);
}

/* A corridor between two open doors on one floor, through free cells:
 * a loop. */
static int ts2_mg_close_loop(int maxlen)
{
    static MgDoor op[MG_OPEN];
    static int16_t prev[MG_GRIDN][MG_GRIDN], tgt[MG_GRIDN][MG_GRIDN];
    static int8_t depth[MG_GRIDN][MG_GRIDN];
    int q[MG_GRIDN * MG_GRIDN], qn = 0, at = 0, n, i, sx, sz, l, end = -1, path[MG_GRIDN * MG_GRIDN];
    int np = 0, cell[64][2], opn[64];
    MgDoor A;

    n = ts2_mg_open(op, MG_OPEN, 1);
    if (n < 2)
        return 0;
    A = op[ts2_mg_rand((uint32_t)n)];
    ts2_mg_outside(&A, 0, &sx, &sz);
    l = A.lvl;
    memset(tgt, 0xFF, sizeof tgt);
    memset(prev, 0xFF, sizeof prev);
    for (i = 0; i < n; i++) {
        int x, z;
        if (op[i].ti == A.ti || op[i].lvl != l)
            continue;
        ts2_mg_outside(&op[i], 0, &x, &z);
        if (tgt[x - MG_GRID0][z - MG_GRID0] < 0)
            tgt[x - MG_GRID0][z - MG_GRID0] = (int16_t)i;
    }
    prev[sx - MG_GRID0][sz - MG_GRID0] = -2;          /* the start */
    depth[sx - MG_GRID0][sz - MG_GRID0] = 0;
    q[qn++] = (sx - MG_GRID0) * MG_GRIDN + (sz - MG_GRID0);
    while (at < qn) {
        int c = q[at++], cx = c / MG_GRIDN, cz = c % MG_GRIDN, s;
        if (tgt[cx][cz] >= 0) {
            end = c;
            break;
        }
        if (depth[cx][cz] >= maxlen)
            continue;
        for (s = 1; s <= 4; s++) {
            int nx = cx + k_mg_out[s][0], nz = cz + k_mg_out[s][1];
            if (nx < 0 || nz < 0 || nx >= MG_GRIDN || nz >= MG_GRIDN || prev[nx][nz] != -1 ||
                !ts2_mg_free(nx + MG_GRID0, nz + MG_GRID0, l))
                continue;
            prev[nx][nz] = (int16_t)c;
            depth[nx][nz] = (int8_t)(depth[cx][cz] + 1);
            q[qn++] = nx * MG_GRIDN + nz;
        }
    }
    if (end < 0)
        return 0;
    for (i = end; i >= 0 && np < 64; i = prev[i / MG_GRIDN][i % MG_GRIDN])
        path[np++] = i;
    if (np > 64)
        return 0;
    for (i = 0; i < np; i++) {
        int c = path[np - 1 - i];                    /* from the start */
        cell[i][0] = c / MG_GRIDN + MG_GRID0;
        cell[i][1] = c % MG_GRIDN + MG_GRID0;
        opn[i] = 0;
    }
    opn[0] |= 1 << (k_mg_opp[A.side] - 1);
    opn[np - 1] |= 1 << (k_mg_opp[op[tgt[end / MG_GRIDN][end % MG_GRIDN]].side] - 1);
    for (i = 0; i + 1 < np; i++) {
        int s;
        for (s = 1; s <= 4; s++)
            if (cell[i][0] + k_mg_out[s][0] == cell[i + 1][0] && cell[i][1] + k_mg_out[s][1] == cell[i + 1][1]) {
                opn[i] |= 1 << (s - 1);
                opn[i + 1] |= 1 << (k_mg_opp[s] - 1);
            }
    }
    return ts2_mg_cells((const int (*)[2])cell, opn, np, l);
}

/* The types this map is made of: the editor's memory meter charges a new
 * type in full and a repeat a third, so a map affords about a dozen; which
 * ones gives it its character. */
static void ts2_mg_palette(int style, int floors)
{
    int pool[30], n, k, i, t, want;

    memset(g_ml.pal, 0, sizeof g_ml.pal);
    g_ml.pal[2] = g_ml.pal[1] = g_ml.pal[9] = 1;
    if (style == MG_MAZE || style == MG_CORRIDORS || ts2_mg_unit() < 0.7f)
        g_ml.pal[17] = 1;
    if (ts2_mg_unit() < 0.5f)
        g_ml.pal[0] = 1;
    want = style == MG_ROOMS ? 3 : style == MG_MIXED ? ts2_mg_int(1, 2) : 1;
    memcpy(pool, k_mg_rooms, sizeof k_mg_rooms);
    for (n = 4, k = 0; k < want && n > 0; k++) {
        i = (int)ts2_mg_rand((uint32_t)n);
        g_ml.pal[pool[i]] = 1;
        pool[i] = pool[--n];
    }
    want = style == MG_OPENAREAS ? 3 : style == MG_MIXED ? ts2_mg_int(1, 2) : 1;
    memcpy(pool, k_mg_large, sizeof k_mg_large);
    for (n = 11, k = 0; k < want && n > 0; k++) {
        i = (int)ts2_mg_rand((uint32_t)n);
        g_ml.pal[pool[i]] = 1;
        pool[i] = pool[--n];
    }
    g_ml.pal[k_mg_adapters[ts2_mg_rand(3)]] = 1;
    if (floors > 1) {
        /* ways up: the ramp, and one or two of the rooms and areas whose
         * floors are joined inside (in this tile set's pads) */
        g_ml.pal[14] = 1;
        for (n = 0, t = 0; t < 30; t++)
            if (t != 14 && t != 29 && ts2_mg_climbs(t))
                pool[n++] = t;
        for (want = ts2_mg_int(1, 2), k = 0; k < want && n > 0; k++) {
            i = (int)ts2_mg_rand((uint32_t)n);
            g_ml.pal[pool[i]] = 1;
            pool[i] = pool[--n];
        }
        if (floors > 2 && ts2_mg_unit() < 0.5f)
            g_ml.pal[8] = 1;
    }
}

/* DEAD ENDS: the single-cell pieces and short straights joined to the map
 * by one doorway or none taken away, and the map built again without them,
 * in the same order (the joins and the meter's sums as they were): once
 * (Shorter), or until none is left (None). Such a piece is a leaf, so
 * nothing else is cut off with it. */
static int ts2_mg_piece(int t) { return t == 0 || t == 1 || t == 2 || t == 9 || t == 17; }

/* The map built again without the tiles marked gone, in the same order (the
 * joins and the meter's sums as they were). */
static void ts2_mg_rebuild(const uint8_t *gone)
{
    static MgTile keep[MG_TILES];
    int i, n;

    for (i = 0, n = 0; i < g_ml.n; i++)
        if (!gone[i])
            keep[n++] = g_ml.t[i];
    memset(g_ml.occ, -1, sizeof g_ml.occ);
    memset(g_ml.owner, 0, sizeof g_ml.owner);
    memset(g_ml.sum, 0, sizeof g_ml.sum);
    memset(g_ml.seen, 0, sizeof g_ml.seen);
    g_ml.third = 0;
    g_ml.n = 0;
    for (i = 0; i < n; i++) {
        int ti = ts2_mg_add(keep[i].type, keep[i].x, keep[i].z, keep[i].l, keep[i].rot, -1);
        g_ml.t[ti].reach = keep[i].reach;
    }
}

static void ts2_mg_trim(int all)
{
    uint8_t gone[MG_TILES];
    int pass, i, k, cut;

    for (pass = 0; pass < (all ? 40 : 1); pass++) {
        memset(gone, 0, sizeof gone);
        cut = 0;
        for (i = 1; i < g_ml.n; i++) {
            MgDoor dd[16];
            int nd, joined = 0;
            if (!ts2_mg_piece(g_ml.t[i].type))
                continue;
            nd = ts2_mg_doors(i, dd);
            for (k = 0; k < nd; k++)
                joined += ts2_mg_faced(&dd[k]);
            if (joined <= 1) {
                gone[i] = 1;
                cut++;
            }
        }
        if (!cut || g_ml.n - cut < 8)
            break;
        ts2_mg_rebuild(gone);
    }
}

/* What the items will cost on the memory meter's last sum (sub_00114E80:
 * 50 for each kind, 1 for each more of a kind), kept free of tiles. */
static const int k_mg_amount_n[5][4] = {
    { 0, 5, 7, 10 },                    /* guns: Gun 1-5 */
    { 0, 5, 6, 10 },                    /* ammo */
    { 0, 1, 3, 5 },                     /* health */
    { 0, 1, 2, 4 },                     /* armour */
    { 0, 2, 4, 8 },                     /* power-ups */
};
static const int k_mg_amount_kinds[5][4] = {
    { 0, 5, 5, 5 }, { 0, 5, 5, 5 }, { 0, 1, 2, 2 }, { 0, 1, 2, 2 }, { 0, 2, 4, 4 },
};

static int ts2_mg_starts_n(void)
{
    int n = 8 * (g_mo.starts + 1);
    if (g_mo.story)
        return 1;                       /* STORY MISSION: the editor's one Start All */
    return g_mo.teams && n > 24 ? 24 : n;   /* the editor's 32 starts, of all three kinds */
}

static uint32_t ts2_mg_item_cost(void)
{
    int a[5], k, kinds = 1, n = ts2_mg_starts_n();

    a[0] = g_mo.guns; a[1] = g_mo.ammo; a[2] = g_mo.health; a[3] = g_mo.armour; a[4] = g_mo.powerups;
    for (k = 0; k < 5; k++) {
        kinds += k_mg_amount_kinds[k][a[k]];
        n += k_mg_amount_n[k][a[k]];
    }
    kinds += 2 * g_mo.teams + 2 * g_mo.bases + g_mo.bag + g_mo.teleports + g_mo.zones;
    n += 8 * g_mo.teams + 2 * g_mo.bases + g_mo.bag + 2 * g_mo.teleports + 4 * g_mo.zones;
    if (g_mo.story) {
        /* STORY MISSION: its three story items and the exit's Location
         * item, and its enemies as the editor counts them, the NPC items
         * (six kinds, up to ten): what they cost in the editor's meter was
         * not traced, so as much as items of those kinds would */
        kinds += 3 + 1 + 6;
        n += 3 + 1 + 10;
    }
    return (uint32_t)(50 * kinds + (n - kinds) + 40);
}

/* MIRRORED: a map whose two halves are the same, one turned half round,
 * so neither team's end is better (Capture the Bag, team games). Half is
 * laid out on the cells x >= 0, then each tile gets a twin of its type
 * turned two quarters more, at the place the half turn about the point
 * (0, seam / 2) puts it: a turned tile is the tile turned about the middle
 * of its box (docs/vr/ts2-game-hooks.md, "Doorways and rotation"), so the
 * twin of a tile of width w and depth d at (x, z) is at (-x - w, seam - z
 * - d). A turn and not a reflection, since a reflected tile is not always
 * one of the game's: every tile has its four turns.
 *
 * The halves meet where a doorway on the line x = 0, facing west, meets
 * its own twin: a doorway of rows start .. start + width - 1 there has its
 * twin on rows seam - start - width .. seam - start - 1, the same rows
 * only when seam = 2 start + width. So the first tile is put at x = 0
 * with a walkable doorway of its ground floor facing west, and seam is
 * taken from it; the half then grows only where its twin will be on the
 * grid (ts2_mg_free). Other doorways on the line meet a twin's wall or a
 * twin's doorway in other rows, and are capped as any doorway that meets
 * nothing. The first tile of the kind asked for, in any of its turns, else
 * a cross or a straight piece. */
static int ts2_mg_seam_first(int want)
{
    const int cand[3] = { want, 17, 2 };
    int c, i, k;

    for (c = 0; c < 3; c++) {
        int t = cand[c], r0 = (int)ts2_mg_rand(4), reach = ts2_mg_entry_group(t, -1);
        for (i = 0; i < 4; i++) {
            int r = (r0 + i) & 3;
            const MgDef *df = &g_mg_def[t][r];
            for (k = 0; k < df->nd; k++) {
                const int *d = df->door[k];
                /* the doorway across the middle row: seam 0 or 1, so the
                 * half keeps nearly the grid's whole depth */
                int z = -(d[4] / 2) - d[2];
                if (d[0] != 4 || d[3] != 0 || g_mg_group[t][k] < 0 || g_mg_group[t][k] != reach)
                    continue;
                if (c > 0) {
                    int one = t;
                    if (!g_ml.pal[t] && !ts2_mg_cost_ok(&one, 1))
                        break;
                }
                g_ml.pal[t] = 1;
                ts2_mg_add(t, 0, z, 0, r, -1);
                g_ml.seam = 2 * (z + d[2]) + d[4];
                g_ml.seam_set = 1;
                return 1;
            }
        }
    }
    return 0;
}

/* The twins added to the half laid out (MIRRORED). 0 if the halves would
 * not meet (the seam's doorway, or every doorway that meets its twin there,
 * gone or not walkable, as a join or a trim can leave it), there is no room
 * for them, or the memory meter would be over. */
static int ts2_mg_mirror(void)
{
    MgDoor dd[16];
    int n = g_ml.n, i, k, nd, meet = 0;

    if (!g_ml.half || !g_ml.seam_set || n < 1 || 2 * n > MG_TILES)
        return 0;
    for (i = 0; i < n; i++) {
        nd = ts2_mg_doors(i, dd);
        for (k = 0; k < nd; k++)
            if (dd[k].side == 4 && dd[k].line == 0 && 2 * dd[k].start + dd[k].wid == g_ml.seam &&
                ts2_mg_live(&dd[k]))
                meet++;
    }
    if (!meet)
        return 0;
    for (i = 0; i < n; i++) {
        /* every twin on the grid and on empty cells, before any is added */
        const MgTile *tl = &g_ml.t[i];
        const MgDef *df = &g_mg_def[tl->type][tl->rot];
        int x = -tl->x - df->w, z = g_ml.seam - tl->z - df->d, a, b, c;
        if (x < MG_GRID0 || x + df->w > MG_GRID0 + MG_GRIDN || z < MG_GRID0 ||
            z + df->d > MG_GRID0 + MG_GRIDN || tl->l < 0 || tl->l + df->lv > MG_LEVELS)
            return 0;
        for (a = 0; a < df->w; a++)
            for (b = 0; b < df->d; b++)
                for (c = 0; c < df->lv; c++)
                    if (g_ml.occ[x + a - MG_GRID0][z + b - MG_GRID0][tl->l + c] >= 0)
                        return 0;
    }
    g_ml.half = 0;
    for (i = 0; i < n; i++) {
        const MgTile *tl = &g_ml.t[i];
        const MgDef *df = &g_mg_def[tl->type][tl->rot];
        int ti = ts2_mg_add(tl->type, -tl->x - df->w, g_ml.seam - tl->z - df->d, tl->l, (tl->rot + 2) & 3,
                            -1);
        if (ti < 0)
            return 0;
        g_ml.t[ti].reach = tl->reach;   /* a turn keeps the doorways' order, so their groups */
    }
    g_ml.nhalf = n;
    return ts2_mg_cost_ok(NULL, 0);
}

static int ts2_mg_walk_check(void);

/* A half laid out and joined (ts2_mg_join_pits) made whole and walked:
 * 0 if every place has a way to and from the first tile, as for any map. */
static int ts2_mg_mirror_check(void)
{
    if (!ts2_mg_mirror()) {
        fprintf(stderr, "[TS2] MapMaker randomizer: the mirrored halves would not meet\n");
        return 1;
    }
    return ts2_mg_walk_check();
}

/* The layout: a first tile, then features grown from open doorways until
 * the size or the memory meter is reached, then loops closed. */
static int ts2_mg_layout(int style, int floors, int target)
{
    static MgDoor op[MG_OPEN], on[MG_OPEN];
    static const float k_w[5][4] = {
        { 0, 0, 0, 0 },                 /* mixed: drawn for each map */
        { 4.0f, 1.0f, 0.4f, 0.6f },     /* corridors */
        { 1.0f, 1.0f, 4.0f, 0.2f },     /* open areas */
        { 1.5f, 0.5f, 0.3f, 4.0f },     /* maze */
        { 2.0f, 4.0f, 1.0f, 0.3f },     /* rooms */
    };
    float w[5], twist, branch, braid, fw[MG_LEVELS], dw[MG_OPEN];
    int t, r, k, stuck = 0, loops, first[11], nf = 0, i;

    memset(&g_ml, 0, sizeof g_ml);
    memset(g_ml.occ, -1, sizeof g_ml.occ);
    g_ml.floors = floors;
    g_ml.half = g_mo.mirror;
    g_ml.reserve = ts2_mg_item_cost();
    for (k = 0; k < 16; k++)
        g_ml.small[k][0] = g_ml.small[k][1] = -1;
    for (i = 0; i < 4; i++)
        for (r = 0; r < 4; r++) {
            const MgDef *df = &g_mg_def[k_mg_small[i]][r];
            int m = 0;
            for (k = 0; k < df->nd; k++)
                m |= 1 << (df->door[k][0] - 1);
            if (g_ml.small[m][0] < 0) {
                g_ml.small[m][0] = k_mg_small[i];
                g_ml.small[m][1] = r;
            }
        }
    if (style == MG_MIXED) {
        w[0] = ts2_mg_between(1.0f, 3.0f);
        w[1] = ts2_mg_between(0.5f, 2.0f);
        w[2] = ts2_mg_between(0.5f, 2.5f);
        w[3] = ts2_mg_between(0.0f, 1.5f);
    } else
        memcpy(w, k_w[style], sizeof k_w[0]);
    {
        static const float k_stairs[3] = { 0.4f, 1.2f, 3.0f };      /* CLIMBING */
        w[4] = floors > 1 ? k_stairs[g_mo.climb] : 0.0f;
    }
    twist = ts2_mg_between(0.15f, 0.6f);
    branch = ts2_mg_between(0.05f, 0.2f);
    braid = ts2_mg_between(0.2f, 0.7f);
    {
        /* drawn either way, so a map with these at Random is laid out as before */
        static const float k_twist[4] = { 0.0f, 0.1f, 0.35f, 0.65f }, k_branch[4] = { 0.0f, 0.03f, 0.12f, 0.25f },
                           k_braid[4] = { 0.0f, 0.0f, 0.35f, 0.85f };
        if (g_mo.twist)
            twist = k_twist[g_mo.twist];
        if (g_mo.branch)
            branch = k_branch[g_mo.branch];
        if (g_mo.braid)
            braid = k_braid[g_mo.braid];
    }
    ts2_mg_palette(style, floors);

    k = style == MG_MIXED ? ts2_mg_int(0, 2) : style == MG_OPENAREAS ? 0 : style == MG_ROOMS ? 1 : 2;
    if (k == 0)
        for (i = 0; i < 11; i++)
            if (g_ml.pal[k_mg_large[i]])
                first[nf++] = k_mg_large[i];
    if (k == 1)
        for (i = 0; i < 4; i++)
            if (g_ml.pal[k_mg_rooms[i]])
                first[nf++] = k_mg_rooms[i];
    if (!nf) {
        first[nf++] = 17;
        if (style == MG_CORRIDORS)
            first[nf++] = 9;
    }
    t = first[ts2_mg_rand((uint32_t)nf)];
    if (g_mo.hall && floors >= g_mg_def[29][0].lv - 1) {
        /* BIG HALL: the three-storey hall in the middle, the map grown from
         * its two doors (both on its ground floor) */
        int hall = 29;
        if (ts2_mg_cost_ok(&hall, 1))
            t = 29;
    }
    if (g_ml.half) {
        if (!ts2_mg_seam_first(t))
            return 0;
        target /= 2;                    /* the other half is the twins */
    } else {
        g_ml.pal[t] = 1;
        ts2_mg_add(t, -(g_mg_def[t][0].w / 2), -(g_mg_def[t][0].d / 2), 0, (int)ts2_mg_rand(4), -1);
    }

    while (g_ml.n < target && stuck < 60) {
        int no = ts2_mg_open(op, MG_OPEN, 0), per[MG_LEVELS], f, fl[MG_LEVELS], nfl = 0, nn = 0, kind,
            got = 0, empty = -1;
        MgDoor D;
        if (!no)
            break;
        memset(per, 0, sizeof per);
        for (i = 0; i < g_ml.n; i++)
            if (g_ml.t[i].l >= 0 && g_ml.t[i].l < MG_LEVELS)
                per[g_ml.t[i].l]++;
        /* a floor first, the emptiest likelier, then one of its doorways,
         * the ones further out likelier */
        for (f = 0; f < MG_LEVELS; f++)
            for (i = 0; i < no; i++)
                if (op[i].lvl == f) {
                    fl[nfl] = f;
                    fw[nfl++] = 1.0f / ((1.0f + per[f]) * sqrtf(1.0f + per[f]));
                    break;
                }
        f = fl[ts2_mg_pick(fw, nfl)];
        for (i = 0; i < no; i++)
            if (op[i].lvl == f) {
                /* SPREAD: further out likelier (much likelier: Wide), or
                 * nearer the middle likelier (Compact) */
                float far = (float)(abs(op[i].line) + abs(op[i].start));
                on[nn] = op[i];
                dw[nn++] = g_mo.spread == 1 ? 1.0f / (1.0f + far / 3.0f)
                         : g_mo.spread == 2 ? 1.0f + far / 2.0f : 1.0f + far / 6.0f;
            }
        D = on[ts2_mg_pick(dw, nn)];
        kind = ts2_mg_pick(w, 5);
        for (f = 0; f < floors && empty < 0; f++)
            if (!per[f])
                empty = f;
        if (floors > 1 && empty > 0 && g_ml.n >= 4 && ts2_mg_unit() < 0.6f) {
            /* a floor with nothing on it yet: stairs, from the floor below */
            int below[MG_OPEN], nb = 0;
            for (i = 0; i < no; i++)
                if (op[i].lvl == empty - 1)
                    below[nb++] = i;
            D = nb ? op[below[ts2_mg_rand((uint32_t)nb)]] : op[ts2_mg_rand((uint32_t)no)];
            kind = 4;
        }
        switch (kind) {
        case 0: got = ts2_mg_corridor(&D, ts2_mg_int(2, 7), twist, branch); break;
        case 1: got = ts2_mg_room(&D); break;
        case 2: got = ts2_mg_area(&D); break;
        case 3: {
            int miss[4], nm = 0;
            for (i = 0; i < 4; i++)
                if (!g_ml.pal[k_mg_small[i]])
                    miss[nm++] = k_mg_small[i];
            if (nm && ts2_mg_cost_ok(miss, nm))
                for (i = 0; i < nm; i++)
                    g_ml.pal[miss[i]] = 1;
            for (i = 0, nm = 0; i < 4; i++)
                nm += !g_ml.pal[k_mg_small[i]];
            got = nm ? 0 : ts2_mg_maze(&D, braid, target + 8 - g_ml.n);
            break;
        }
        default: got = ts2_mg_stairs(&D); break;
        }
        stuck = got ? 0 : stuck + 1;
    }
    loops = style == MG_MAZE ? 6 : style == MG_CORRIDORS ? 5 : style == MG_OPENAREAS ? 2
          : style == MG_ROOMS ? 3 : ts2_mg_int(2, 5);
    if (g_mo.loops)
        loops = g_mo.loops == 1 ? 1 : g_mo.loops == 2 ? 3 : 8;     /* LOOPS: few, some, many */
    for (i = 0; i < loops * 4 && loops > 0; i++)
        if (ts2_mg_close_loop(ts2_mg_int(3, 12)))
            loops--;
    if (g_mo.dead)
        ts2_mg_trim(g_mo.dead == 2);
    return g_ml.n;
}

/* The whole map walked, as the game's bots will walk it: the graph the game
 * builds as the level loads (sub_0012E440 reads each tile's pads,
 * sub_00130720 ties the tiles). Each tile's own pad links (flag 2: one way,
 * a drop); across tiles only the game's doorway pads (its table,
 * k_ts2_mapgen.door_pads) of doorways not capped, each facing its angle less
 * 90 a turn (0, 90, 180 or 270 exactly, or none). In load order each such
 * pad not yet tied is tied both ways to the nearest pad of the opposite
 * facing in another tile nearer than 3.5; if there is none, one way down to
 * the nearest drop-target pad in another tile nearer than 3.5, and further
 * than 0.75, to the point 5 below it: the bots' drop, and where a player
 * falls too, a wide doorway's floor not reaching across the other tile.
 *
 * Maps had areas one could drop into with no stairs back up, starts in such
 * places sometimes, and bots standing still there, unable to move: the check
 * used to count a doorway as joining every pad by it, so a tile whose two
 * floor areas meet only at a doorway (type 26's far side, below a ledge off
 * its raised floor, and others) counted as one area even with that doorway
 * capped, and starts and items went into the part one could only drop into.
 * Now a place fails if it has no way back to the first tile, whether or not
 * the graph says one can get there, and a tile fails if no part of it can
 * be got to. The first used to count only places the graph reaches, and
 * maps with a fall into a pit with no way out still passed: the graph has
 * the drops the bots take, but a player, or a bot knocked about in a fight,
 * goes over edges and through openings where no link leads, so a place the
 * graph never reaches is not one nobody gets into. (A pad below a ledge
 * that the graph does not reach is counted only if it has no way back:
 * one that has one is somewhere one can walk out of.) A bridge hall's ramp
 * (types 11 and 24: from the floor up beside the bridge to a landing on
 * it, one link or two; the hall's other links are level or drops) counts
 * going up only once the hall's floor has a way back without it. Walked
 * into from the rest of the map, the hall is a way between floors. Entered
 * only by dropping off the bridge, from the other half of the floor the
 * ramp is behind the bridge with its side looking like a wall: such a hall
 * was a pit in play, where a player found no way out and the bots that
 * dropped in with them stood still. An open doorway on its floor is not
 * enough: one onto a piece that leads nowhere else (a join's adapter with
 * its other doorways capped) only made the pit bigger, and the ramp still
 * counted. So the walk is made with every hall's ramp left out, and each
 * hall's ramp is put in once a pad of its floor has a way back, again until
 * no more are: a hall's floor needs a way out at floor level, by a join if
 * need be. The walk starts at the first tile's pad tied to the earliest
 * tile laid after it, the way the map grew out of it: the first such pad
 * in load order could be one tied to a join's piece, inside the very place
 * being checked. Starts and items go only on pads walkable to and back
 * (g_mg_walk_ok). 0 is the only answer
 * the rules allow: a map that is not 0 has its pits joined to the rest
 * (ts2_mg_join_pits), and if that cannot be done it is laid out again and
 * never kept (ts2_mj_step). -1 if it could not be checked. */
static int ts2_mg_walk_check(void)
{
    int *base, *tile_of, *dir, *ef, *et, *off, *roff, *adj, *radj, *stack, *list, *mate, *hr;
    float *wx, *wy, *wz;
    uint8_t *drop, *tied, *pair, *fwd, *home, *hopen;
    int total = 0, ne = 0, emax = 0, ti, i, j, k, root = -1, traps = 0, nl = 0, nr = 0;

    g_mg_walk_known = 0;
    if (g_ml.n < 1 || g_ml.n > MG_TILES)
        return -1;
    if (!(base = (int *)malloc(sizeof(int) * (MG_TILES + 1))))
        return -1;
    for (ti = 0; ti < g_ml.n; ti++) {
        int t = g_ml.t[ti].type;
        base[ti] = total;
        total += g_mg_npad[t];
        emax += g_mg_ne[t];
    }
    base[g_ml.n] = total;
    emax += 2 * total;
    tile_of = (int *)malloc(sizeof(int) * (size_t)(total + 1));
    dir = (int *)calloc((size_t)total + 1, sizeof(int));
    list = (int *)malloc(sizeof(int) * (size_t)(total + 1));
    stack = (int *)malloc(sizeof(int) * (size_t)(total + 1));
    wx = (float *)malloc(sizeof(float) * (size_t)(total + 1));
    wy = (float *)malloc(sizeof(float) * (size_t)(total + 1));
    wz = (float *)malloc(sizeof(float) * (size_t)(total + 1));
    drop = (uint8_t *)calloc((size_t)total + 1, 1);
    tied = (uint8_t *)calloc((size_t)total + 1, 1);
    pair = (uint8_t *)calloc((size_t)total + 1, 1);
    fwd = (uint8_t *)calloc((size_t)total + 1, 1);
    home = (uint8_t *)calloc((size_t)total + 1, 1);
    ef = (int *)malloc(sizeof(int) * (size_t)(emax + 1));
    et = (int *)malloc(sizeof(int) * (size_t)(emax + 1));
    off = (int *)calloc((size_t)total + 2, sizeof(int));
    roff = (int *)calloc((size_t)total + 2, sizeof(int));
    adj = (int *)malloc(sizeof(int) * (size_t)(emax + 1));
    radj = (int *)malloc(sizeof(int) * (size_t)(emax + 1));
    mate = (int *)malloc(sizeof(int) * (size_t)(total + 1));
    hr = (int *)malloc(sizeof(int) * 3 * (size_t)(emax + 1));     /* the halls' ramp links: from, to, tile */
    hopen = (uint8_t *)calloc((size_t)g_ml.n + 1, 1);
    if (!tile_of || !dir || !list || !stack || !wx || !wy || !wz || !drop || !tied || !pair || !fwd || !home ||
        !ef || !et || !off || !roff || !adj || !radj || !mate || !hr || !hopen) {
        traps = -1;
        goto out;
    }
    if (total <= 0)
        goto out;
    /* The pads where the level puts them: each tile's turned (a turn takes
     * a point (u, v) of a tile w by d cells to (6d - v, u)), moved to its
     * cell and floor; their facings and ties as the level loads them. */
    for (ti = 0; ti < g_ml.n; ti++) {
        const MgTile *tl = &g_ml.t[ti];
        int t = tl->type, b = base[ti], nd, r;
        MgDoor dd[16];
        unsigned capped = 0;
        nd = ts2_mg_doors(ti, dd);
        for (k = 0; k < nd; k++)
            if (!ts2_mg_faced(&dd[k]))
                capped |= 1u << k;
        for (k = 0; k < g_mg_npad[t]; k++) {
            float u = g_mg_pxyz[t][k][0], v = g_mg_pxyz[t][k][2], a = g_mg_pang[t][k];
            int w = g_mg_def[t][0].w, d = g_mg_def[t][0].d;
            for (r = 0; r < tl->rot; r++) {
                float nu = 6.0f * (float)d - v;
                int sw = w;
                v = u;
                u = nu;
                w = d;
                d = sw;
            }
            tile_of[b + k] = ti;
            mate[b + k] = -1;
            wx[b + k] = u + 6.0f * (float)tl->x;
            wy[b + k] = g_mg_pxyz[t][k][1] + 5.0f * (float)tl->l;
            wz[b + k] = v + 6.0f * (float)tl->z;
            drop[b + k] = g_mg_pdrop[t][k];
            if (!g_mg_pdoor[t][k])
                continue;
            if (capped & g_mg_pdoor[t][k]) {
                tied[b + k] = 1;        /* a capped doorway's: never tied across */
                continue;
            }
            a -= 90.0f * (float)tl->rot;
            if (a < 0.0f)
                a += 360.0f;
            dir[b + k] = a == 0.0f ? 0x40000 : a == 90.0f ? 0x20000 : a == 180.0f ? 0x10000 :
                         a == 270.0f ? 0x80000 : 0;
        }
        /* the tile's own links, pad to pad (not its doorway nodes); a
         * bridge hall's ramp kept apart, put in once its floor has a way
         * back without it (below) */
        for (i = 0; i < g_mg_ne[t]; i++) {
            int from = g_mg_ef[t][i], to = g_mg_et[t][i];
            if (from >= g_mg_npad[t] || to >= g_mg_npad[t] || ne >= emax)
                continue;
            if ((t == 11 || t == 24) && g_mg_pxyz[t][to][1] - g_mg_pxyz[t][from][1] > 1.0f) {
                hr[3 * nr] = b + from;
                hr[3 * nr + 1] = b + to;
                hr[3 * nr++ + 2] = ti;
                continue;
            }
            ef[ne] = b + from;
            et[ne++] = b + to;
        }
    }
    /* The ties, in load order (sub_00130720). */
    for (i = 0; i < total; i++)
        if (dir[i])
            list[nl++] = i;
    for (i = 0; i < total; i++) {
        int want, best = -1;
        float bd = 3.5f;
        if (!dir[i] || tied[i])
            continue;
        want = (dir[i] >> 2 & 0x30000) | (dir[i] & 0x30000) << 2;
        for (j = 0; j < nl; j++) {
            int q = list[j];
            float dx, dy, dz, dd;
            if (!(dir[q] & want) || tile_of[q] == tile_of[i])
                continue;
            dx = wx[q] - wx[i];
            dy = wy[q] - wy[i];
            dz = wz[q] - wz[i];
            dd = sqrtf(dx * dx + dy * dy + dz * dz);
            if (dd < bd) {
                bd = dd;
                best = q;
            }
        }
        if (best >= 0) {
            if (ne + 2 <= emax) {
                ef[ne] = i; et[ne++] = best;
                ef[ne] = best; et[ne++] = i;
            }
            tied[i] = tied[best] = pair[i] = pair[best] = 1;
            mate[i] = best;
            mate[best] = i;
            continue;
        }
        bd = 3.5f;
        for (j = 0; j < total; j++) {
            float dx, dy, dz, dd;
            if (!drop[j] || tile_of[j] == tile_of[i])
                continue;
            dx = wx[j] - wx[i];
            dy = wy[j] - (wy[i] - 5.0f);
            dz = wz[j] - wz[i];
            dd = sqrtf(dx * dx + dy * dy + dz * dz);
            if (dd < bd && dd > 0.75f) {
                bd = dd;
                best = j;
            }
        }
        if (best >= 0) {
            if (ne < emax) {
                ef[ne] = i;
                et[ne++] = best;
            }
            tied[i] = tied[best] = 1;
        }
    }
    /* From the first tile: the pad of it tied both ways to the earliest
     * tile laid after it (the way the map grew out of it; a join's pieces
     * are laid last), or one of its reached group. */
    for (k = 0; k < g_mg_npad[g_ml.t[0].type]; k++) {
        int p = base[0] + k;
        if (pair[p] && mate[p] >= 0 && (root < 0 || tile_of[mate[p]] < tile_of[mate[root]]))
            root = p;
    }
    for (k = 0; k < g_mg_npad[g_ml.t[0].type] && root < 0; k++)
        if (g_mg_scc[g_ml.t[0].type][k] == g_ml.t[0].reach)
            root = base[0] + k;
    if (root < 0) {
        traps = 1;
        goto out;
    }
    for (;;) {
        int pass, r, more = 0;
        /* laid out (CSR), each way */
        memset(off, 0, sizeof(int) * (size_t)(total + 2));
        memset(roff, 0, sizeof(int) * (size_t)(total + 2));
        for (i = 0; i < ne; i++) {
            off[ef[i] + 1]++;
            roff[et[i] + 1]++;
        }
        for (i = 0; i < total; i++) {
            off[i + 1] += off[i];
            roff[i + 1] += roff[i];
        }
        memcpy(list, off, sizeof(int) * (size_t)total);
        for (i = 0; i < ne; i++)
            adj[list[ef[i]]++] = et[i];
        memcpy(list, roff, sizeof(int) * (size_t)total);
        for (i = 0; i < ne; i++)
            radj[list[et[i]]++] = ef[i];
        memset(fwd, 0, (size_t)total + 1);
        memset(home, 0, (size_t)total + 1);
        for (pass = 0; pass < 2; pass++) {
            uint8_t *mark = pass ? home : fwd;
            int *o = pass ? roff : off, *a = pass ? radj : adj, sp = 0;
            mark[root] = 1;
            stack[sp++] = root;
            while (sp) {
                int v = stack[--sp], e;
                for (e = o[v]; e < o[v + 1]; e++)
                    if (!mark[a[e]]) {
                        mark[a[e]] = 1;
                        stack[sp++] = a[e];
                    }
            }
        }
        /* Each hall not yet open whose floor (a pad below 1 in the tile)
         * now has a way back: its ramp put in, and the walk made again. */
        for (r = 0; r < nr; r++) {
            int h = hr[3 * r + 2], ht = g_ml.t[h].type, hb = base[h];
            if (hopen[h])
                continue;
            for (k = 0; k < g_mg_npad[ht]; k++)
                if (g_mg_pxyz[ht][k][1] < 1.0f && home[hb + k])
                    break;
            hopen[h] = k < g_mg_npad[ht] ? 2 : 3;      /* 2 opened now, 3 not yet */
        }
        for (r = 0; r < nr; r++)
            if (hopen[hr[3 * r + 2]] == 2 && ne < emax) {
                ef[ne] = hr[3 * r];
                et[ne++] = hr[3 * r + 1];
                more = 1;
            }
        for (r = 0; r < nr; r++) {
            uint8_t *o = &hopen[hr[3 * r + 2]];
            *o = *o == 2 ? 1 : *o == 3 ? 0 : *o;
        }
        if (!more)
            break;
    }
    /* Every pad, got to or not: the graph shows where the bots walk, not
     * everywhere one can end up (see above). */
    for (i = 0; i < total; i++)
        traps += !home[i];
    for (ti = 0; ti < g_ml.n; ti++) {
        int b = base[ti], np = base[ti + 1] - b, any = 0;
        for (k = 0; k < np; k++) {
            any |= fwd[b + k] && home[b + k];
            if (k < MG_PADS) {
                g_mg_walk_ok[ti][k] = fwd[b + k] && home[b + k];
                g_mg_walk_home[ti][k] = home[b + k];
            }
        }
        if (!any && np)
            traps++;                    /* a tile one cannot get to */
    }
    g_mg_walk_known = 1;
out:
    free(base);
    free(tile_of);
    free(dir);
    free(list);
    free(stack);
    free(wx);
    free(wy);
    free(wz);
    free(drop);
    free(tied);
    free(pair);
    free(fwd);
    free(home);
    free(ef);
    free(et);
    free(off);
    free(roff);
    free(adj);
    free(radj);
    free(mate);
    free(hr);
    free(hopen);
    return traps;
}

/* PITS JOINED. The layout grows from a doorway when the tile's pads join it
 * to the part the map entered by, through any of the tile's doorways, open
 * or not (ts2_mg_pad_info joins each doorway to the pads along it). So a
 * part that meets the rest only at a doorway left capped is cut off, and so
 * is whatever was grown from it: type 26's low strip under the end of its
 * raised floor, which one drops into off the ledge, meets its main floor
 * only along its two side doorways. Laying such a map out again would make
 * the tiles that have such parts turn up far less often than the rest
 * (type 26 kept in about a third of the layouts it was in), so each place
 * with no way back is joined to the map instead. A free doorway by it gets a
 * piece: on a wide doorway an adapter, which alone joins the parts it runs
 * along, and if that is not enough, or on a narrow doorway, a corridor of
 * single cells to the nearest free narrow doorway on that floor by a place
 * one can walk to and back. A join is kept only if the check then finds
 * fewer places with no way back. When no join can be made, the memory meter
 * is nearly always the reason (a layout grows until it is full): tiles are
 * taken away to make room, and the joins tried again (ts2_mg_join_cut).
 * Returns the check's count for the map as left (0: none left), -1 if it
 * could not be checked. */
#define MG_JOIN_ROUNDS 24               /* joins kept, at most */
#define MG_JOIN_TRIES 24                /* doorways tried for each */
#define MG_JOIN_PATH 24                 /* a corridor's cells, at most */
static uint8_t g_mg_keep_ml[sizeof g_ml];
static uint8_t g_mg_keep_ok[sizeof g_mg_walk_ok], g_mg_keep_home[sizeof g_mg_walk_home];

/* The pads by doorway k of tile ti, as the last check left them: bit 1 one
 * walkable to and back, bit 2 one with no way back, bit 4 one not got to. */
static int ts2_mg_door_pads(int ti, int k)
{
    int t = g_ml.t[ti].type, p, s = 0;

    for (p = 0; p < g_mg_npad[t] && p < MG_PADS; p++)
        if (g_mg_pdoor[t][p] >> k & 1)
            s |= g_mg_walk_ok[ti][p] ? 1 : g_mg_walk_home[ti][p] ? 4 : 2;
    return s;
}

/* A tile with no pad walkable to and back (one the check counts whole). */
static int ts2_mg_tile_lost(int ti)
{
    int t = g_ml.t[ti].type, p;

    for (p = 0; p < g_mg_npad[t] && p < MG_PADS; p++)
        if (g_mg_walk_ok[ti][p])
            return 0;
    return g_mg_npad[t] > 0;
}

/* A doorway nothing faces, on one of the map's floors, its cells outside free. */
static int ts2_mg_door_free(const MgDoor *d)
{
    int i, x, z;

    if (d->lvl < 0 || d->lvl >= g_ml.floors || ts2_mg_faced(d))
        return 0;
    for (i = 0; i < d->wid; i++) {
        ts2_mg_outside(d, i, &x, &z);
        if (!ts2_mg_free(x, z, d->lvl))
            return 0;
    }
    return 1;
}

/* Single cells from the narrow doorway S to the nearest free narrow doorway
 * on its floor with a pad walkable to and back by it, of the first old
 * tiles (those the last check saw). */
static int ts2_mg_join_path(const MgDoor *S, int old)
{
    static int16_t prev[MG_GRIDN][MG_GRIDN], tgt[MG_GRIDN][MG_GRIDN];
    static int8_t depth[MG_GRIDN][MG_GRIDN];
    static MgDoor goal[MG_OPEN];
    int q[MG_GRIDN * MG_GRIDN], qn = 0, at = 0, ng = 0, ti, k, nd, sx, sz, l = S->lvl, end = -1, np = 0, i;
    int path[MG_GRIDN * MG_GRIDN], cell[64][2], opn[64];
    MgDoor dd[16];

    memset(tgt, 0xFF, sizeof tgt);
    memset(prev, 0xFF, sizeof prev);
    for (ti = 0; ti < old; ti++) {
        nd = ts2_mg_doors(ti, dd);
        for (k = 0; k < nd && ng < MG_OPEN; k++) {
            int x, z;
            if (dd[k].wid != 1 || dd[k].lvl != l || !ts2_mg_door_free(&dd[k]) || !(ts2_mg_door_pads(ti, k) & 1))
                continue;
            ts2_mg_outside(&dd[k], 0, &x, &z);
            if (tgt[x - MG_GRID0][z - MG_GRID0] < 0) {
                tgt[x - MG_GRID0][z - MG_GRID0] = (int16_t)ng;
                goal[ng++] = dd[k];
            }
        }
    }
    ts2_mg_outside(S, 0, &sx, &sz);
    if (!ng || !ts2_mg_free(sx, sz, l))
        return 0;
    prev[sx - MG_GRID0][sz - MG_GRID0] = -2;        /* the start */
    depth[sx - MG_GRID0][sz - MG_GRID0] = 0;
    q[qn++] = (sx - MG_GRID0) * MG_GRIDN + (sz - MG_GRID0);
    while (at < qn) {
        int c = q[at++], cx = c / MG_GRIDN, cz = c % MG_GRIDN, s;
        if (tgt[cx][cz] >= 0) {
            end = c;
            break;
        }
        if (depth[cx][cz] >= MG_JOIN_PATH - 1)
            continue;
        for (s = 1; s <= 4; s++) {
            int nx = cx + k_mg_out[s][0], nz = cz + k_mg_out[s][1];
            if (nx < 0 || nz < 0 || nx >= MG_GRIDN || nz >= MG_GRIDN || prev[nx][nz] != -1 ||
                !ts2_mg_free(nx + MG_GRID0, nz + MG_GRID0, l))
                continue;
            prev[nx][nz] = (int16_t)c;
            depth[nx][nz] = (int8_t)(depth[cx][cz] + 1);
            q[qn++] = nx * MG_GRIDN + nz;
        }
    }
    if (end < 0)
        return 0;
    for (i = end; i >= 0 && np < 64; i = prev[i / MG_GRIDN][i % MG_GRIDN])
        path[np++] = i;
    for (i = 0; i < np; i++) {
        int c = path[np - 1 - i];                    /* from the start */
        cell[i][0] = c / MG_GRIDN + MG_GRID0;
        cell[i][1] = c % MG_GRIDN + MG_GRID0;
        opn[i] = 0;
    }
    opn[0] |= 1 << (k_mg_opp[S->side] - 1);
    opn[np - 1] |= 1 << (k_mg_opp[goal[tgt[end / MG_GRIDN][end % MG_GRIDN]].side] - 1);
    for (i = 0; i + 1 < np; i++) {
        int s;
        for (s = 1; s <= 4; s++)
            if (cell[i][0] + k_mg_out[s][0] == cell[i + 1][0] && cell[i][1] + k_mg_out[s][1] == cell[i + 1][1]) {
                opn[i] |= 1 << (s - 1);
                opn[i + 1] |= 1 << (k_mg_opp[s] - 1);
            }
    }
    return ts2_mg_cells((const int (*)[2])cell, opn, np, l);
}

/* One join from the free doorway D, kept if the check then counts fewer
 * than traps: the new count, or -1 (the map as it was). */
static int ts2_mg_join_one(MgDoor D, int traps)
{
    int old = g_ml.n, t2, ti, j, m, k, nn = 0, narrow[16];
    MgDoor nx[16];

    memcpy(g_mg_keep_ml, &g_ml, sizeof g_ml);
    memcpy(g_mg_keep_ok, g_mg_walk_ok, sizeof g_mg_walk_ok);
    memcpy(g_mg_keep_home, g_mg_walk_home, sizeof g_mg_walk_home);
    if (D.wid != 1) {
        /* any of the adapters, not only the map's own (the memory meter
         * still has the last word, ts2_mg_cost_ok) */
        for (k = 0; k < 3; k++)
            g_ml.pal[k_mg_adapters[k]] = 1;
        if ((ti = ts2_mg_attach(k_mg_adapters, 3, &D, &j)) < 0)
            goto undo;
        t2 = ts2_mg_walk_check();
        if (t2 >= 0 && t2 < traps)
            return t2;
        m = ts2_mg_onward(ti, j, nx);
        for (k = 0; k < m; k++)
            if (nx[k].wid == 1)
                narrow[nn++] = k;
        for (k = nn - 1; k > 0; k--) {
            int r = (int)ts2_mg_rand((uint32_t)k + 1), s = narrow[k];
            narrow[k] = narrow[r];
            narrow[r] = s;
        }
        for (k = 0; k < nn; k++)
            if (ts2_mg_join_path(&nx[narrow[k]], old))
                break;
        if (k == nn)
            goto undo;
    } else if (!ts2_mg_join_path(&D, old))
        goto undo;
    t2 = ts2_mg_walk_check();
    if (t2 >= 0 && t2 < traps)
        return t2;
undo:
    memcpy(&g_ml, g_mg_keep_ml, sizeof g_ml);
    memcpy(g_mg_walk_ok, g_mg_keep_ok, sizeof g_mg_walk_ok);
    memcpy(g_mg_walk_home, g_mg_keep_home, sizeof g_mg_walk_home);
    return -1;
}

/* Joins, one after another, while each lowers the count traps (the last
 * check's): the count left. */
static int ts2_mg_join_rounds(int traps)
{
    static MgDoor cand[MG_OPEN];
    MgDoor dd[16];
    int round, nc, ti, k, nd, i, t2;

    for (round = 0; traps > 0 && round < MG_JOIN_ROUNDS; round++) {
        int pass, from = 0;
        /* doorways by a place with no way back first, then those of tiles
         * no part of which can be got to (one can leave them, not reach
         * them); each lot in a random order */
        for (nc = 0, pass = 0; pass < 2; pass++, from = nc) {
            for (ti = 0; ti < g_ml.n; ti++) {
                int lost = pass && ts2_mg_tile_lost(ti);
                nd = ts2_mg_doors(ti, dd);
                for (k = 0; k < nd && nc < MG_OPEN; k++) {
                    int s = ts2_mg_door_pads(ti, k);
                    if ((pass ? lost && (s & 4) && !(s & 2) : (s & 2)) && ts2_mg_door_free(&dd[k]))
                        cand[nc++] = dd[k];
                }
            }
            for (i = nc - 1; i > from; i--) {
                int r = from + (int)ts2_mg_rand((uint32_t)(i - from) + 1);
                MgDoor s = cand[i];
                cand[i] = cand[r];
                cand[r] = s;
            }
        }
        for (i = 0, t2 = -1; i < nc && i < MG_JOIN_TRIES && t2 < 0; i++)
            t2 = ts2_mg_join_one(cand[i], traps);
        if (t2 < 0)
            break;
        traps = t2;
    }
    return round ? ts2_mg_walk_check() : traps;
}

/* Tiles taken away to make the joins possible, and the joins tried again,
 * kept only if the count then falls: what = 0 the tiles no part of which
 * can be got to though every part has a way out (of no use to anyone, and
 * room on the meter), 1 the dead ends (DEAD ENDS above) a layer at a time,
 * or once none is left the tile on the end of a branch that frees the most,
 * up to MG_JOIN_CUTS times, until the joins work: the meter is nearly
 * always full when they fail (a layout grows until it is), and a dead end
 * may sit across a doorway by a pit. */
#define MG_JOIN_CUTS 6
static uint8_t g_mg_keep2_ml[sizeof g_ml];

/* A tile joined to the map by one doorway or none, every pad of it
 * walkable to and back (not the root: the check walks from it). */
static int ts2_mg_leaf(int ti)
{
    MgDoor dd[16];
    int t = g_ml.t[ti].type, nd = ts2_mg_doors(ti, dd), joined = 0, k, p;

    for (k = 0; k < nd; k++)
        joined += ts2_mg_faced(&dd[k]);
    if (ti == 0 || joined > 1)
        return 0;
    for (p = 0; p < g_mg_npad[t] && p < MG_PADS; p++)
        if (!g_mg_walk_ok[ti][p])
            return 0;
    return 1;
}

static int ts2_mg_join_cut(int what, int traps)
{
    uint8_t gone[MG_TILES];
    int ti, cut, pass, t2 = traps, any = 0;

    memcpy(g_mg_keep2_ml, &g_ml, sizeof g_ml);
    for (pass = 0; pass < (what ? MG_JOIN_CUTS : 1) && t2 > 0; pass++) {
        memset(gone, 0, sizeof gone);
        for (ti = 1, cut = 0; ti < g_ml.n; ti++) {
            int t = g_ml.t[ti].type, p, ok = 1;
            if (what == 0) {
                for (p = 0; p < g_mg_npad[t] && p < MG_PADS; p++)
                    ok &= !g_mg_walk_ok[ti][p] && g_mg_walk_home[ti][p];
                ok &= g_mg_npad[t] > 0;
            } else {
                ok = ts2_mg_piece(t) && ts2_mg_leaf(ti);
            }
            gone[ti] = (uint8_t)ok;
            cut += ok;
        }
        if (what && !cut) {
            /* no dead end left (DEAD ENDS None takes them all): the one
             * other tile on the end of a branch that frees the most */
            int best = -1, n[30], most = 0;
            memset(n, 0, sizeof n);
            for (ti = 0; ti < g_ml.n; ti++)
                n[g_ml.t[ti].type]++;
            for (ti = 1; ti < g_ml.n; ti++) {
                int t = g_ml.t[ti].type, c = (int)g_mg_def[t][0].cost[3];
                if (n[t] > 1)
                    c /= 3;
                if (ts2_mg_leaf(ti) && c > most) {
                    most = c;
                    best = ti;
                }
            }
            if (best >= 0) {
                gone[best] = 1;
                cut = 1;
            }
        }
        if (!cut || g_ml.n - cut < 8)
            break;
        ts2_mg_rebuild(gone);
        any = 1;
        t2 = ts2_mg_walk_check();
        if (t2 > 0)
            t2 = ts2_mg_join_rounds(t2);
        if (t2 < 0)
            break;
    }
    if (!any)
        return traps;
    if (t2 >= 0 && t2 < traps)
        return t2;
    memcpy(&g_ml, g_mg_keep2_ml, sizeof g_ml);
    return ts2_mg_walk_check();
}

static int ts2_mg_join_pits(void)
{
    int traps = ts2_mg_join_rounds(ts2_mg_walk_check());

    if (traps > 0)
        traps = ts2_mg_join_cut(0, traps);
    if (traps > 0)
        traps = ts2_mg_join_cut(1, traps);
    return traps;
}

/* The lights, with theme presets. Each tile has a light colour (its
 * record's +0xC: red, green, blue, 0xFF; the editor's white is 0xFEFEFEFF)
 * and an effect (+0x10: mode * 4 + speed, the editor's FIXED, FLICKER,
 * SWITCH, PULSE and SLOW, MEDIUM, FAST, texts 1753-1759; the built-in maps'
 * 9, 12 and 13 are Switch medium, Pulse slow and Pulse medium) with its
 * phase (+0x11). The map is split into a few zones round tiles picked at
 * random, each lit in one colour of the preset (THEME: by the tile set),
 * single cells a little dimmer; LIGHT EFFECTS sets how many tiles flicker,
 * switch or pulse (HORROR flickers, NEON switches and pulses). */
static uint32_t g_mg_light[MG_TILES];
static uint8_t g_mg_fx[MG_TILES], g_mg_phase[MG_TILES];
static int g_mg_floor_preset[MG_LEVELS], g_mg_floor_groups;   /* each floor's scheme (LIGHTING's numbers) */

static uint32_t ts2_mg_scale(uint32_t rgb, float k)
{
    uint32_t r = (uint32_t)((float)(rgb >> 16 & 0xFF) * k), g = (uint32_t)((float)(rgb >> 8 & 0xFF) * k),
             b = (uint32_t)((float)(rgb & 0xFF) * k);
    return (r > 0xFE ? 0xFE : r) << 16 | (g > 0xFE ? 0xFE : g) << 8 | (b > 0xFE ? 0xFE : b);
}

static uint32_t ts2_mg_random_colour(void)
{
    float h = ts2_mg_between(0.0f, 6.0f), s = ts2_mg_between(0.35f, 0.8f), v = ts2_mg_between(0.85f, 1.0f);
    float f = h - (float)(int)h, p = v * (1.0f - s), q = v * (1.0f - s * f), u = v * (1.0f - s * (1.0f - f));
    float r, g, b;

    switch ((int)h % 6) {
    case 0: r = v; g = u; b = p; break;
    case 1: r = q; g = v; b = p; break;
    case 2: r = p; g = v; b = u; break;
    case 3: r = p; g = q; b = v; break;
    case 4: r = u; g = p; b = v; break;
    default: r = v; g = p; b = q; break;
    }
    return (uint32_t)(r * 254.0f) << 16 | (uint32_t)(g * 254.0f) << 8 | (uint32_t)(b * 254.0f);
}

static void ts2_mg_lights(int set)
{
    static const uint32_t k_theme[5][4] = {
        { 0x80FEFE, 0xFE70FE, 0x7090FE, 0xE0E0FE },     /* Virtual: cyan, magenta, blue, cool white */
        { 0xFEC070, 0xD0E0FE, 0xFE9850, 0xB8B8B8 },     /* Industrial: sodium, cold white, amber, grey */
        { 0xFED898, 0xFEB868, 0xE0C8A0, 0xFEF0D0 },     /* Victorian: gaslight, amber, sepia, warm white */
        { 0x78FE78, 0xB070FE, 0x60FEC8, 0xD0FE70 },     /* Alien: green, purple, teal, acid */
        { 0xFEA848, 0x8898FE, 0xD05050, 0xE8D8B8 },     /* Gothic: candle, moonlight, blood, bone */
    };
    static const uint32_t k_pal[8][6] = {
        { 0xFEFEFE },                                           /* plain */
        { 0 },                                                  /* theme: above */
        { 0xFEE0B0, 0xFED090, 0xFEB878, 0xFEC8A0 },             /* warm */
        { 0xC8DCFE, 0xA8C4FE, 0xD8F0FE, 0xB8B8FE },             /* cold */
        { 0x909090, 0x8890A0, 0xA09080, 0x808080 },             /* dim */
        { 0xD03030, 0x902020, 0xFE5040, 0x705050 },             /* horror */
        { 0xFE40FE, 0x40FEFE, 0xFEFE40, 0x40FE60, 0xFE4060, 0x5050FE },     /* neon */
        { 0 },                                                  /* random: drawn */
    };
    static const int k_npal[8] = { 1, 4, 4, 4, 4, 4, 6, 0 };
    static const float k_corridor[4] = { 0.9f, 1.0f, 0.6f, 1.25f };     /* CORRIDOR LIGHT */
    int preset = (int)(g_mg_lighting + 0.5f), fx = (int)(g_mg_light_fx + 0.5f), i, z, at, f, groups;
    int nz[MG_LEVELS], zt[MG_LEVELS][12];
    float fxp;
    uint32_t zc[MG_LEVELS][12];

    if (preset < 0 || preset > 7)
        preset = 1;
    fxp = fx <= 0 ? 0.0f : fx == 1 ? 0.12f : 0.35f;
    /* FLOOR LIGHTING, per floor: the ground floor in LIGHTING's scheme, each
     * floor above in another, none of them twice while there are others. */
    groups = g_mo.floor_light && g_ml.floors > 1 ? g_ml.floors : 1;
    g_mg_floor_preset[0] = preset;
    {
        int pool[8], np = 0, p;
        for (p = 1; p < 8; p++)
            if (p != preset)
                pool[np++] = p;
        for (f = 1; f < MG_LEVELS; f++) {
            if (f >= groups || !np) {
                g_mg_floor_preset[f] = preset;
                continue;
            }
            p = (int)ts2_mg_rand((uint32_t)np);
            g_mg_floor_preset[f] = pool[p];
            pool[p] = pool[--np];
        }
    }
    g_mg_floor_groups = groups;
    for (f = 0; f < groups; f++) {
        /* the zones: a few tiles (of this floor's), each lit in one colour of
         * its scheme, every tile in its nearest zone's */
        int cand[MG_TILES], nc = 0, pr = g_mg_floor_preset[f];
        for (i = 0; i < g_ml.n; i++)
            if (groups == 1 || g_ml.t[i].l == f)
                cand[nc++] = i;
        nz[f] = g_mo.light_zones == 0 ? 1 : g_mo.light_zones == 2 ? ts2_mg_int(8, 12) : ts2_mg_int(3, 6);
        at = (int)ts2_mg_rand(6);
        if (!nc)
            nz[f] = 0;
        for (z = 0; z < nz[f]; z++) {
            zt[f][z] = cand[ts2_mg_rand((uint32_t)nc)];
            if (pr == 7)
                zc[f][z] = ts2_mg_random_colour();
            else if (pr == 1)
                zc[f][z] = k_theme[set >= 0 && set < 5 ? set : 0][(at + z) % 4];
            else
                zc[f][z] = k_pal[pr][(at + z) % k_npal[pr]];
        }
    }
    for (i = 0; i < g_ml.n; i++) {
        const MgTile *tl = &g_ml.t[i];
        const MgDef *df = &g_mg_def[tl->type][tl->rot];
        float best = 1e9f, cx = (float)tl->x + 0.5f * (float)df->w, cz = (float)tl->z + 0.5f * (float)df->d;
        uint32_t c = 0xFEFEFE;
        int g = groups == 1 ? 0 : tl->l < 0 ? 0 : tl->l >= groups ? groups - 1 : tl->l;
        int pr = g_mg_floor_preset[g];
        for (z = 0; z < nz[g]; z++) {
            const MgTile *o = &g_ml.t[zt[g][z]];
            const MgDef *od = &g_mg_def[o->type][o->rot];
            float dx = cx - ((float)o->x + 0.5f * (float)od->w), dz = cz - ((float)o->z + 0.5f * (float)od->d);
            float dl = 4.0f * (float)(tl->l - o->l), d = dx * dx + dz * dz + dl * dl;
            if (d < best) {
                best = d;
                c = zc[g][z];
            }
        }
        if (df->w * df->d == 1)
            c = ts2_mg_scale(c, k_corridor[g_mo.corridor_light]);  /* a single cell: a little dimmer, as before */
        if (g_mo.bright != 1.0f)
            c = ts2_mg_scale(c, g_mo.bright);                       /* BRIGHTNESS % */
        g_mg_light[i] = c << 8 | 0xFFu;
        g_mg_fx[i] = 0;
        g_mg_phase[i] = 0;
        if (fxp > 0.0f && ts2_mg_unit() < fxp) {
            float u = ts2_mg_unit();
            int mode = pr == 5 ? 1 : pr == 6 ? (u < 0.5f ? 2 : 3) : u < 0.55f ? 3 : u < 0.8f ? 1 : 2;
            int speed = pr == 5 ? ts2_mg_int(1, 2) : ts2_mg_int(0, 2);
            if (g_mo.fx_kind)
                mode = g_mo.fx_kind == 1 ? 1 : g_mo.fx_kind == 2 ? 3 : 2;  /* flicker, pulse, switch */
            if (g_mo.fx_speed)
                speed = g_mo.fx_speed - 1;                              /* slow, medium, fast */
            g_mg_fx[i] = (uint8_t)(mode * 4 + speed);
            g_mg_phase[i] = (uint8_t)(2 * ts2_mg_int(0, 3));
        }
    }
}

static uint32_t ts2_mg_crc32(const uint8_t *b, uint32_t n)
{
    uint32_t c = 0xFFFFFFFFu, i;
    int k;

    for (i = 0; i < n; i++) {
        c ^= b[i];
        for (k = 0; k < 8; k++)
            c = c & 1 ? (c >> 1) ^ 0xEDB88320u : c >> 1;
    }
    return ~c;
}

static void ts2_mg_put32(uint8_t *b, uint32_t v)
{
    b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); b[2] = (uint8_t)(v >> 16); b[3] = (uint8_t)(v >> 24);
}

/* The map's five guns as weapon slots: a set's first five (repeated if it
 * has fewer), or five different guns at random. */
static void ts2_mg_guns(uint16_t guns[5])
{
    static const uint16_t k_default[5] = { 16, 22, 13, 10, 20 };
    int at = (int)(g_mg_guns + 0.5f), pool[16], np = 0, t, k, n = 0;
    uint32_t set = 0;

    memcpy(guns, k_default, sizeof k_default);
    if (at == 1) {
        /* ANY GUNS: five different guns. */
        while (n < 5) {
            int s = 1 + (int)ts2_mg_rand(39);
            for (k = 0; k < n && guns[k] != s; k++)
                ;
            if (k == n && ts2_rando_gun_slot(s))
                guns[n++] = (uint16_t)s;
        }
        return;
    }
    if (at >= 2 && at <= 15)
        set = ts2_rando_theme_set(at - 2);
    if (!set) {
        /* RANDOM SET, or a custom set that is blank: one of the sets that is not. */
        for (t = 0; t < 9 + (int)k_ts2_rando.ncustom && np < 16; t++)
            if (ts2_rando_theme_set(t))
                pool[np++] = t;
        if (np)
            set = ts2_rando_theme_set(pool[ts2_mg_rand((uint32_t)np)]);
    }
    if (set) {
        uint32_t m = TS2_MEM32(set + 4), j;
        int got[5];
        for (j = 0; j < m && j < 15 && n < 5; j++) {
            int32_t s = (int32_t)TS2_MEM32(set + 8 + 4 * j);
            if (s >= 1 && s <= 39)
                got[n++] = s;
        }
        for (k = 0; n && k < 5; k++)
            guns[k] = (uint16_t)got[k % n];
    }
}

/* The items, the game modes' own too (where the bags go, and the like),
 * each on a spot of its tile one can walk to. The editor's item types (its
 * table at 0x3458B0 in the USA release, 61 of 20 bytes: +0 the item's text,
 * +2 the group its limit is kept by, +8 a team or colour): 0 Start All, 1-2
 * Start Team RED and BLUE, 3-7 a teleport (red, green, blue, yellow, cyan;
 * two of a colour are its two ends), 8-9 Bag Base RED and BLUE, 10-14 Gun
 * 1-5, 15-19 Ammo 1-5, 24 the Bag Tag bag, 26-27 health, 28-29 armour,
 * 30-33 power-ups, 59 a zone. Its limits (0x345848): 32 starts of all three
 * kinds together, one of each bag base, two of each teleport, one bag, four
 * zones, 12 power-ups. In the built-in arenas an item's parameter (+4) is
 * 4, but for starts and teleports (0-7: which way they face, it seems);
 * these get 4.
 *
 * The order: the two ends of the map (the spots furthest apart) with a bag
 * base and four team starts each, then the starts for everyone, each the
 * furthest from those before it; the bag nearest the middle; teleports,
 * each pair's ends far apart; zones on the bigger tiles, spread out; then
 * the pickups, each on a tile with nothing yet where it can be (ITEM
 * PLACES: anywhere, rooms and open areas, or the highest floor). */
static int g_mi_n, g_mi_max, g_mi_ns;
static int g_mi_st[1024], g_mi_sid[1024];
static float g_mi_sx[1024], g_mi_sz[1024], g_mi_sl[1024];
static float g_mi_px[128], g_mi_pz[128], g_mi_pl[128];     /* where each item taken is */
static uint8_t g_mi_tag[128];           /* each item's link tag (+8): STORY MISSION's, else 0 */
static uint8_t g_mi_used[MG_TILES];
static int16_t *g_mi_type;
static uint32_t *g_mi_tile, *g_mi_spot;

static float ts2_mi_d2(int i, float x, float z, float l)
{
    float ex = g_mi_sx[i] - x, ez = g_mi_sz[i] - z, el = 3.0f * (g_mi_sl[i] - l);
    return ex * ex + ez * ez + el * el;
}

static void ts2_mi_take(int i, int type)
{
    if (g_mi_n >= g_mi_max || i < 0 || i >= g_mi_ns)
        return;
    g_mi_type[g_mi_n] = (int16_t)type;
    g_mi_tag[g_mi_n] = 0;
    g_mi_tile[g_mi_n] = (uint32_t)g_mi_st[i];
    g_mi_spot[g_mi_n] = (uint32_t)g_mi_sid[i];
    g_mi_px[g_mi_n] = g_mi_sx[i];
    g_mi_pz[g_mi_n] = g_mi_sz[i];
    g_mi_pl[g_mi_n++] = g_mi_sl[i];
    g_mi_used[g_mi_st[i]] = 1;
    g_mi_ns--;
    g_mi_st[i] = g_mi_st[g_mi_ns];
    g_mi_sid[i] = g_mi_sid[g_mi_ns];
    g_mi_sx[i] = g_mi_sx[g_mi_ns];
    g_mi_sz[i] = g_mi_sz[g_mi_ns];
    g_mi_sl[i] = g_mi_sl[g_mi_ns];
}

/* The spot furthest from the items taken from `from` up to `to` (a spot at
 * random if none), on a tile with nothing yet if there is one (and a bigger
 * tile if big). On a mirrored map, from their twins too (where the items
 * of the other half will be). */
static int ts2_mi_far_in(int from, int to, int big)
{
    int i, j, best = -1, pass, seen = 0;
    float far = -1.0f;

    for (pass = 0; pass < 3 && best < 0; pass++)
        for (i = 0; i < g_mi_ns; i++) {
            const MgTile *tl = &g_ml.t[g_mi_st[i]];
            const MgDef *df = &g_mg_def[tl->type][tl->rot];
            float near = 1e9f;
            if (pass == 0 && (g_mi_used[g_mi_st[i]] || (big && df->w * df->d < 2)))
                continue;
            if (pass == 1 && g_mi_used[g_mi_st[i]])
                continue;
            if (from >= to) {
                if (ts2_mg_rand((uint32_t)++seen) == 0)
                    best = i;           /* none to be far from: one at random */
                continue;
            }
            for (j = from; j < to; j++) {
                float d = ts2_mi_d2(i, g_mi_px[j], g_mi_pz[j], g_mi_pl[j]);
                if (g_ml.nhalf > 0) {
                    float e = ts2_mi_d2(i, -g_mi_px[j], (float)g_ml.seam - g_mi_pz[j], g_mi_pl[j]);
                    if (e < d)
                        d = e;
                }
                if (d < near)
                    near = d;
            }
            if (near > far) {
                far = near;
                best = i;
            }
        }
    return best;
}

static int ts2_mi_far(int from, int big)
{
    return ts2_mi_far_in(from, g_mi_n, big);
}

/* The spot nearest (x, z, l), on another tile than those with items if it
 * can be. */
static int ts2_mi_near(float x, float z, float l)
{
    int i, best = -1, pass;
    float bd = 1e9f;

    for (pass = 0; pass < 2 && best < 0; pass++)
        for (i = 0; i < g_mi_ns; i++) {
            float d;
            if (pass == 0 && g_mi_used[g_mi_st[i]])
                continue;
            d = ts2_mi_d2(i, x, z, l);
            if (d < bd) {
                bd = d;
                best = i;
            }
        }
    return best;
}

/* A pickup's spot: on a tile with nothing yet if there is one, as ITEM
 * PLACES asks where it can. */
static int ts2_mi_pickup(void)
{
    static int pick[1024];
    int np = 0, i, top = 0, pass;

    for (i = 0; i < g_mi_ns; i++)
        if ((int)g_mi_sl[i] > top)
            top = (int)g_mi_sl[i];
    for (pass = 0; pass < 3 && !np; pass++)
        for (i = 0; i < g_mi_ns; i++) {
            const MgTile *tl = &g_ml.t[g_mi_st[i]];
            const MgDef *df = &g_mg_def[tl->type][tl->rot];
            if (pass < 2 && g_mi_used[g_mi_st[i]])
                continue;
            if (pass == 0 && g_mo.place == 1 && df->w * df->d < 2)
                continue;               /* in rooms and open areas */
            if (pass == 0 && g_mo.place == 2 && (top == 0 || tl->l < top))
                continue;               /* on the highest floor */
            pick[np++] = i;
        }
    return np ? pick[ts2_mg_rand((uint32_t)np)] : -1;
}

/* The spot nearest (x, z, l), whatever is on its tile. */
static int ts2_mi_nearest(float x, float z, float l)
{
    int i, best = -1;
    float bd = 1e9f;

    for (i = 0; i < g_mi_ns; i++)
        if (ts2_mi_d2(i, x, z, l) < bd) {
            bd = ts2_mi_d2(i, x, z, l);
            best = i;
        }
    return best;
}

/* The spot as near the same way from the two ends as can be: on a tile with
 * nothing yet if one is within a cell of the best, else the best wherever
 * it is (the middle of a mirrored map is often already taken by the bag). */
static int ts2_mi_between(float ax, float az, float al, float bx, float bz, float bl)
{
    int i, best = -1, free = -1;
    float bd = 1e9f, fd = 1e9f;

    for (i = 0; i < g_mi_ns; i++) {
        float d = fabsf(sqrtf(ts2_mi_d2(i, ax, az, al)) - sqrtf(ts2_mi_d2(i, bx, bz, bl)));
        if (d < bd) {
            bd = d;
            best = i;
        }
        if (!g_mi_used[g_mi_st[i]] && d < fd) {
            fd = d;
            free = i;
        }
    }
    return free >= 0 && fd <= bd + 1.0f ? free : best;
}

/* FAIR STARTS: the map's n gun pickups (Gun 1-5, items 10-14) placed for
 * the starts, the items before starts_end (team starts, bases, starts for
 * everyone; the first of them the furthest apart). The five guns ordered by
 * what they are (ts2_rando_role: a pistol first, heavy last; one with no
 * role counted as an automatic): the lightest two beside the starts, on the
 * start's own tile where there is room, one a start in turn, as many as
 * half the pickups; the heaviest, about one in four of the pickups,
 * halfway between the two ends where the map has them (team starts or
 * bases: neither team nearer), else as far from every start as can be; the
 * rest the middle three in turn, each where pickups go. ends: the two
 * ends, or NULL. */
static void ts2_mi_fair_guns(const uint16_t *guns, int n, int starts_end, const float *ends)
{
    int order[5], role[5], i, j, k, placed = 0, near, heavy, starts[128], ns = 0;

    for (k = 0; k < 5; k++) {
        order[k] = k;
        role[k] = ts2_rando_role((int32_t)guns[k]);
        if (role[k] == 0)
            role[k] = 2;
    }
    for (i = 1; i < 5; i++)
        for (j = i; j > 0 && role[order[j - 1]] > role[order[j]]; j--) {
            k = order[j];
            order[j] = order[j - 1];
            order[j - 1] = k;
        }
    for (i = 0; i < starts_end && i < g_mi_n && ns < 128; i++)
        if (g_mi_type[i] <= 2)
            starts[ns++] = i;
    near = n / 2 < ns ? n / 2 : ns;
    heavy = (n + 3) / 4;
    for (i = 0; i < near && placed < n; i++) {
        int at = ts2_mi_nearest(g_mi_px[starts[i]], g_mi_pz[starts[i]], g_mi_pl[starts[i]]);
        if (at < 0)
            break;
        ts2_mi_take(at, 10 + order[i & 1]);
        placed++;
    }
    for (i = 0; i < heavy && placed < n; i++) {
        int at = ends ? ts2_mi_between(ends[0], ends[1], ends[2], ends[3], ends[4], ends[5])
                      : ts2_mi_far_in(0, starts_end, 0);
        if (at < 0)
            break;
        ts2_mi_take(at, 10 + order[4 - (i & 1)]);
        placed++;
    }
    for (i = 0; placed < n; i++) {
        int at = ts2_mi_pickup();
        if (at < 0)
            break;
        ts2_mi_take(at, 10 + order[1 + i % 3]);
        placed++;
    }
    fprintf(stderr, "[TS2] MapMaker randomizer: fair starts: %d guns, %d by the %d starts (the "
            "lightest, slots %d and %d), %d %s (the heaviest, slots %d and %d)\n", placed, near, ns,
            guns[order[0]], guns[order[1]], heavy, ends ? "halfway between the ends" : "far from them",
            guns[order[4]], guns[order[3]]);
}

/* STORY MISSION: the MapMaker randomizer's map made a one-player mission,
 * as the editor's Advanced mode makes one (the arcade lists Story for a
 * MapMaker map whose modes have 0x80 and that has a logic chunk, 0x2E, for
 * one player; it is level 100 in game mode 4). Built as the game's own
 * story maps are (built-ins 005-007):
 *   - enemies (chunk 2B, ten records): each one character, standing guard
 *     or walking between two pads (ping-pong), facing one of eight ways,
 *     from the map's character list (built-in 001's, set 1, none of the
 *     characters the game treats as special) with one of the map's guns
 *     an enemy can carry, appearing when the game starts (trigger 0). One
 *     to a tile, spread out, the first the furthest from the start, none
 *     on the start's tile or within three cells of it;
 *   - story items (47, 49-58 in the map: Ankh to Duty Free, story kind
 *     item - 49), each a Pickup trigger (Collected) by its tile and the
 *     pad its spot stands by, as far from the start and each other as can
 *     be;
 *   - the exit: the tile furthest from the start (one with two walkable
 *     pads if there is one), lit green and pulsing, where any of up to
 *     MS_EXITS of its walkable pads is the exit: a Location trigger asks
 *     for the player within 1.5 units of its pad in each of x, y and z
 *     (0x2200C8, a cell 6), so one pad alone could be walked past. A
 *     Location item (60, not built in play) marks it for the editor;
 *   - objectives (actions of type 7, op 12): kill them all (a logic of all
 *     the kills), recover the items (all the pickups), get to the exit (a
 *     logic for each exit pad: the pad and every other objective's
 *     triggers at once; kills and pickups stay true, so the exit is
 *     reached last). The game ends the level when all are complete.
 * Kept within the game's bounds: ten enemy types, a logic's ten triggers
 * (kills + items + 1 <= 10), twelve objectives, 127 characters a text,
 * every tile and pad index one the map has (the game does not check). */
#define MS_ENEMIES 9
#define MS_ITEMS 3
#define MS_EXITS 6
#define MS_TAG_EXIT 11                  /* tags above the enemies' ids, 1-10, as the editor gives them */
#define MS_TAG_ITEM 12
#define MS_TAG_OBJ 20
static struct {
    int on, kind;                       /* kind: 1 hunt, 2 fetch, 3 both */
    int nenemy, nitem, nexit, exit_tile, patrols, start_tile;
    struct { int tile, pad, tile2, pad2, mode, chr, gun, facing; } e[MS_ENEMIES];
    struct { int item, kind, tile, pad; } it[MS_ITEMS];
    int exit_pad[MS_EXITS];
    int kill_obj, item_obj;             /* objectives asked for (kills, items) */
    char obj[3][128];                   /* kill them, recover them, the exit ("" none) */
    char brief[320];
} g_ms;
static const char *const k_ms_item_names[10] = { "Ankh", "Bag of Cash", "Secret Files", "Secret Plans",
                                                 "Artefact", "Jewels", "Brain", "Remains", "Ransom",
                                                 "Duty Free" };

static float ts2_ms_d2(int ti, float x, float z, float l)
{
    const MgTile *tl = &g_ml.t[ti];
    const MgDef *df = &g_mg_def[tl->type][tl->rot];
    float dx = (float)tl->x + 0.5f * (float)df->w - x, dz = (float)tl->z + 0.5f * (float)df->d - z,
          dl = 3.0f * ((float)tl->l - l);
    return dx * dx + dz * dz + dl * dl;
}

/* A walkable pad of tile ti (not a doorway's nor one bots drop onto, if it
 * can be), other than avoid; -1 none. */
static int ts2_ms_pad(int ti, int avoid)
{
    static int cand[MG_PADS];
    int t = g_ml.t[ti].type, np = g_mg_npad[t] < MG_PADS ? g_mg_npad[t] : MG_PADS, nc = 0, k, pass;

    for (pass = 0; pass < 2 && !nc; pass++)
        for (k = 0; k < np; k++)
            if (g_mg_walk_ok[ti][k] && k != avoid && (pass || (!g_mg_pdoor[t][k] && !g_mg_pdrop[t][k])))
                cand[nc++] = k;
    return nc ? cand[ts2_mg_rand((uint32_t)nc)] : -1;
}

static int ts2_ms_walkable(int ti)
{
    int t = g_ml.t[ti].type, np = g_mg_npad[t] < MG_PADS ? g_mg_npad[t] : MG_PADS, k, n = 0;
    for (k = 0; k < np; k++)
        n += g_mg_walk_ok[ti][k] != 0;
    return n;
}

/* The mission laid on the map's items (after the rest; one Start All among
 * them), from the items' stream. guns: the map's five. */
static void ts2_ms_place(const uint16_t *guns)
{
    static const int k_hunt[4] = { 5, 6, 8, 9 }, k_guard[4] = { 3, 4, 5, 6 };
    float sx = 0.0f, sz = 0.0f, sl = 0.0f, best;
    int i, k, j, st = -1, want_items = 0, want_enemies, size = g_mo.size < 0 ? 0 : g_mo.size > 3 ? 3 : g_mo.size;
    int used[MG_TILES], slot[5], nslot = 0;
    char what[96];

    memset(&g_ms, 0, sizeof g_ms);
    g_ms.exit_tile = g_ms.start_tile = -1;
    if (!g_mo.story)
        return;
    if (!g_mg_walk_known) {
        fprintf(stderr, "[TS2] MapMaker randomizer: no story mission: the walk check had no answer\n");
        return;
    }
    for (i = 0; i < g_mi_n; i++)
        if (g_mi_type[i] == 0) {
            st = (int)g_mi_tile[i];
            sx = g_mi_px[i]; sz = g_mi_pz[i]; sl = g_mi_pl[i];
            break;
        }
    if (st < 0) {
        fprintf(stderr, "[TS2] MapMaker randomizer: no story mission: no start\n");
        return;
    }
    g_ms.start_tile = st;
    g_ms.kind = g_mo.story == 1 ? 1 + (int)ts2_mg_rand(3) : g_mo.story - 1;
    memset(used, 0, sizeof used);
    used[st] = 1;

    /* the exit */
    for (best = -1.0f, i = 0; i < g_ml.n; i++) {
        float d = ts2_ms_d2(i, sx, sz, sl) + (ts2_ms_walkable(i) >= 2 ? 1000.0f : 0.0f);
        if (i != st && ts2_ms_walkable(i) >= 1 && d > best) {
            best = d;
            g_ms.exit_tile = i;
        }
    }
    if (g_ms.exit_tile >= 0) {
        int ti = g_ms.exit_tile, t = g_ml.t[ti].type, np = g_mg_npad[t] < MG_PADS ? g_mg_npad[t] : MG_PADS;
        int all[MG_PADS], na = 0;
        for (k = 0; k < np; k++)
            if (g_mg_walk_ok[ti][k])
                all[na++] = k;
        for (k = 0; k < MS_EXITS && k < na; k++)
            g_ms.exit_pad[g_ms.nexit++] = all[na <= MS_EXITS ? k : k * na / MS_EXITS];
        used[ti] = 1;
        for (i = 0; i < g_mi_ns; i++)
            if (g_mi_st[i] == ti) {
                ts2_mi_take(i, 60);     /* the Location item: the exit, for the editor */
                g_mi_tag[g_mi_n - 1] = MS_TAG_EXIT;
                break;
            }
    }

    /* the story items, as far from the start and each other as can be */
    if (g_ms.kind >= 2)
        want_items = size == 0 ? 1 + (int)ts2_mg_rand(2) : g_ms.kind == 3 ? 1 + (int)ts2_mg_rand(2)
                                                                           : 1 + (int)ts2_mg_rand(3);
    for (k = 0; k < want_items; k++) {
        int at = -1, pass, type, s, t, kind, dup;
        for (pass = 0; pass < 2 && at < 0; pass++)
            for (best = -1.0f, i = 0; i < g_mi_ns; i++) {
                float d = ts2_mi_d2(i, sx, sz, sl);
                if (g_mi_st[i] == g_ms.exit_tile || g_mi_st[i] == st || (pass == 0 && g_mi_used[g_mi_st[i]]))
                    continue;
                for (j = 0; j < g_ms.nitem; j++) {
                    float e = ts2_mi_d2(i, g_mi_px[g_ms.it[j].item], g_mi_pz[g_ms.it[j].item],
                                        g_mi_pl[g_ms.it[j].item]);
                    if (e < d)
                        d = e;
                }
                if (d > best) {
                    best = d;
                    at = i;
                }
            }
        if (at < 0)
            break;
        do {
            kind = (int)ts2_mg_rand(10);
            for (dup = 0, j = 0; j < g_ms.nitem; j++)
                dup |= g_ms.it[j].kind == kind;
        } while (dup);
        type = 49 + kind;
        ts2_mi_take(at, type);
        g_mi_tag[g_mi_n - 1] = (uint8_t)(MS_TAG_ITEM + g_ms.nitem);
        t = g_ml.t[g_mi_tile[g_mi_n - 1]].type;
        for (s = 0; s < g_mg_nspot[t] && (int)g_mg_spot[t][s] != (int)g_mi_spot[g_mi_n - 1]; s++)
            ;
        if (s >= g_mg_nspot[t] || g_mg_spot_pad[t][s] < 0) {
            g_mi_n--;                   /* no pad to tell its pickup by: not this one */
            continue;
        }
        g_ms.it[g_ms.nitem].item = g_mi_n - 1;
        g_ms.it[g_ms.nitem].kind = kind;
        g_ms.it[g_ms.nitem].tile = (int)g_mi_tile[g_mi_n - 1];
        g_ms.it[g_ms.nitem].pad = g_mg_spot_pad[t][s];
        g_ms.nitem++;
    }

    /* the enemies: one to a tile, each the furthest from the start and
     * those before it, none within three cells of the start */
    want_enemies = g_ms.kind == 2 ? k_guard[size] : k_hunt[size];
    if (want_enemies > MS_ENEMIES - g_ms.nitem)
        want_enemies = MS_ENEMIES - g_ms.nitem;
    for (k = 0; k < 5; k++)
        if (guns && ts2_rando_ai_slot((int32_t)guns[k]))
            slot[nslot++] = k;
    for (k = 0; k < want_enemies; k++) {
        int at = -1, pad;
        for (best = -1.0f, i = 0; i < g_ml.n; i++) {
            float d = ts2_ms_d2(i, sx, sz, sl);
            if (used[i] && i != g_ms.exit_tile)
                continue;
            if (i == g_ms.exit_tile) {
                for (j = 0; j < g_ms.nenemy && g_ms.e[j].tile != i; j++)
                    ;
                if (j < g_ms.nenemy)
                    continue;           /* one guard at the exit at most */
            }
            if (d < 9.0f || !ts2_ms_walkable(i))
                continue;
            for (j = 0; j < g_ms.nenemy; j++) {
                const MgTile *o = &g_ml.t[g_ms.e[j].tile];
                const MgDef *od = &g_mg_def[o->type][o->rot];
                float c = ts2_ms_d2(i, (float)o->x + 0.5f * (float)od->w, (float)o->z + 0.5f * (float)od->d,
                                    (float)o->l);
                if (c < d)
                    d = c;
            }
            d += 0.25f * ts2_mg_unit();     /* ties broken at random */
            if (d > best) {
                best = d;
                at = i;
            }
        }
        if (at < 0 || (pad = ts2_ms_pad(at, -1)) < 0)
            break;
        used[at] = 1;
        g_ms.e[g_ms.nenemy].tile = at;
        g_ms.e[g_ms.nenemy].pad = pad;
        g_ms.e[g_ms.nenemy].tile2 = g_ms.e[g_ms.nenemy].pad2 = -1;
        g_ms.e[g_ms.nenemy].mode = 0;
        if (ts2_mg_rand(3) == 0) {
            /* a patrol: to a pad of another tile on its floor, 1.5 to 4 cells away */
            int cand[MG_TILES], nc = 0;
            const MgTile *a = &g_ml.t[at];
            const MgDef *ad = &g_mg_def[a->type][a->rot];
            float ax = (float)a->x + 0.5f * (float)ad->w, az = (float)a->z + 0.5f * (float)ad->d;
            for (i = 0; i < g_ml.n; i++) {
                float d = ts2_ms_d2(i, ax, az, (float)a->l);
                if (i != at && i != st && g_ml.t[i].l == a->l && d >= 2.25f && d <= 16.0f && ts2_ms_walkable(i))
                    cand[nc++] = i;
            }
            if (nc) {
                int t2 = cand[ts2_mg_rand((uint32_t)nc)], p2 = ts2_ms_pad(t2, -1);
                if (p2 >= 0) {
                    g_ms.e[g_ms.nenemy].tile2 = t2;
                    g_ms.e[g_ms.nenemy].pad2 = p2;
                    g_ms.e[g_ms.nenemy].mode = 1;
                    g_ms.patrols++;
                }
            }
        }
        g_ms.e[g_ms.nenemy].chr = (int)ts2_mg_rand(10);
        g_ms.e[g_ms.nenemy].gun = nslot ? slot[ts2_mg_rand((uint32_t)nslot)] : 0;
        g_ms.e[g_ms.nenemy].facing = (int)ts2_mg_rand(8);
        g_ms.nenemy++;
    }

    /* the objectives and the briefing */
    g_ms.kill_obj = g_ms.kind != 2 && g_ms.nenemy > 0;
    g_ms.item_obj = g_ms.kind >= 2 && g_ms.nitem > 0;
    if (g_ms.kill_obj)
        snprintf(g_ms.obj[0], sizeof g_ms.obj[0], "Eliminate all %d enemies", g_ms.nenemy);
    if (g_ms.item_obj) {
        int n = 0;
        n += snprintf(g_ms.obj[1] + n, sizeof g_ms.obj[1] - (size_t)n, "Recover the %s",
                      k_ms_item_names[g_ms.it[0].kind]);
        for (k = 1; k < g_ms.nitem; k++)
            n += snprintf(g_ms.obj[1] + n, sizeof g_ms.obj[1] - (size_t)n, "%s the %s",
                          k == g_ms.nitem - 1 ? " and" : ",", k_ms_item_names[g_ms.it[k].kind]);
    }
    if (g_ms.nexit > 0)
        snprintf(g_ms.obj[2], sizeof g_ms.obj[2], "Get to the exit, where the green light pulses");
    if (!g_ms.kill_obj && !g_ms.item_obj && !g_ms.nexit) {
        fprintf(stderr, "[TS2] MapMaker randomizer: no story mission: nowhere to put one\n");
        return;
    }
    {
        int n = snprintf(g_ms.brief, sizeof g_ms.brief, "A mission made by the VR randomizer.");
        if (g_ms.kill_obj)
            n += snprintf(g_ms.brief + n, sizeof g_ms.brief - (size_t)n, " Eliminate all %d enemies%s",
                          g_ms.nenemy, g_ms.item_obj ? "," : ".");
        if (g_ms.item_obj)
            n += snprintf(g_ms.brief + n, sizeof g_ms.brief - (size_t)n, " %s%s.",
                          g_ms.kill_obj ? "recover" : "Recover", g_ms.obj[1] + 7);
        if (g_ms.nexit)
            snprintf(g_ms.brief + n, sizeof g_ms.brief - (size_t)n, " %s the exit, where the green light "
                     "pulses.", g_ms.kill_obj || g_ms.item_obj ? "Then get to" : "Get to");
    }
    g_ms.on = 1;
    snprintf(what, sizeof what, "%s", g_ms.kind == 1 ? "hunt" : g_ms.kind == 2 ? "fetch" : "hunt and fetch");
    fprintf(stderr, "[TS2] MapMaker randomizer: story mission (%s): %d enemies (%d walking), %d story "
            "item%s, the exit on tile %d (%d pads); \"%s\"\n", what, g_ms.nenemy, g_ms.patrols, g_ms.nitem,
            g_ms.nitem == 1 ? "" : "s", g_ms.exit_tile, g_ms.nexit, g_ms.brief);
}

static int ts2_mg_items(int16_t *type, uint32_t *tile, uint32_t *spot, int max, const uint16_t *guns)
{
    float ax = 0.0f, az = 0.0f, al = 0.0f, bx = 0.0f, bz = 0.0f, bl = 0.0f;
    float sx = 0.0f, sz = 0.5f * (float)g_ml.seam;     /* MIRRORED: the seam's middle */
    int ti, s, i, k, from, a[5], ends = g_mo.teams || g_mo.bases, nh = g_ml.nhalf, starts_end;

    g_mi_type = type;
    g_mi_tile = tile;
    g_mi_spot = spot;
    g_mi_max = max < 128 ? max : 128;
    g_mi_n = g_mi_ns = 0;
    for (ti = 0; ti < (nh > 0 ? nh : g_ml.n); ti++) {
        const MgTile *tl = &g_ml.t[ti];
        const MgDef *df = &g_mg_def[tl->type][tl->rot];
        for (s = 0; s < g_mg_nspot[tl->type] && g_mi_ns < 1024; s++) {
            /* only where the last check could walk to and back (not a pit
             * one can only drop into); its group if it had no answer */
            int g = g_mg_spot_group[tl->type][s], pk = g_mg_spot_pad[tl->type][s];
            if (g_mg_walk_known ? pk < 0 || !g_mg_walk_ok[ti][pk] : g >= 0 && g != tl->reach)
                continue;
            g_mi_st[g_mi_ns] = ti;
            g_mi_sid[g_mi_ns] = (int)g_mg_spot[tl->type][s];
            g_mi_sx[g_mi_ns] = (float)tl->x + 0.5f * (float)df->w;
            g_mi_sz[g_mi_ns] = (float)tl->z + 0.5f * (float)df->d;
            g_mi_sl[g_mi_ns++] = (float)tl->l;
        }
    }
    memset(g_mi_used, 0, sizeof g_mi_used);
    if (ends && g_mi_ns > 0 && nh > 0) {
        /* MIRRORED: the red end the half's spot furthest from the seam's
         * middle; the blue end is its twin */
        int pa = 0;
        float far = -1.0f;
        for (i = 0; i < g_mi_ns; i++)
            if (ts2_mi_d2(i, sx, sz, 0.0f) > far) {
                far = ts2_mi_d2(i, sx, sz, 0.0f);
                pa = i;
            }
        ax = g_mi_sx[pa]; az = g_mi_sz[pa]; al = g_mi_sl[pa];
        if (g_mo.bases)
            ts2_mi_take(ts2_mi_near(ax, az, al), 8);        /* Bag Base RED */
        if (g_mo.teams)
            for (k = 0; k < 4; k++)
                ts2_mi_take(ts2_mi_near(ax, az, al), 1);    /* Start Team RED */
    } else if (ends && g_mi_ns > 1) {
        /* the two ends: the spot furthest from one at random, then the one
         * furthest from that */
        int r = (int)ts2_mg_rand((uint32_t)g_mi_ns), pa = r, pb;
        float far = -1.0f;
        for (i = 0; i < g_mi_ns; i++)
            if (ts2_mi_d2(i, g_mi_sx[r], g_mi_sz[r], g_mi_sl[r]) > far) {
                far = ts2_mi_d2(i, g_mi_sx[r], g_mi_sz[r], g_mi_sl[r]);
                pa = i;
            }
        ax = g_mi_sx[pa]; az = g_mi_sz[pa]; al = g_mi_sl[pa];
        for (far = -1.0f, pb = pa, i = 0; i < g_mi_ns; i++)
            if (ts2_mi_d2(i, ax, az, al) > far) {
                far = ts2_mi_d2(i, ax, az, al);
                pb = i;
            }
        bx = g_mi_sx[pb]; bz = g_mi_sz[pb]; bl = g_mi_sl[pb];
        if (g_mo.bases) {
            ts2_mi_take(ts2_mi_near(ax, az, al), 8);        /* Bag Base RED */
            ts2_mi_take(ts2_mi_near(bx, bz, bl), 9);        /* Bag Base BLUE */
        }
        if (g_mo.teams)
            for (k = 0; k < 4; k++) {
                ts2_mi_take(ts2_mi_near(ax, az, al), 1);    /* Start Team RED */
                ts2_mi_take(ts2_mi_near(bx, bz, bl), 2);    /* Start Team BLUE */
            }
    }
    from = g_mi_n;
    for (k = nh > 0 ? ts2_mg_starts_n() / 2 : ts2_mg_starts_n(); k > 0; k--)
        ts2_mi_take(ts2_mi_far(from, 0), 0);                 /* Start All */
    starts_end = g_mi_n;
    if (g_mo.bag && g_mi_ns > 0) {
        /* the Bag Tag bag: in the middle, between the two ends if there are
         * any, else of all the spots (MIRRORED: by the seam's middle, the
         * one item with no twin) */
        float mx = 0.0f, mz = 0.0f, ml = 0.0f;
        if (nh > 0) {
            mx = sx; mz = sz;
        } else if (ends) {
            mx = 0.5f * (ax + bx); mz = 0.5f * (az + bz); ml = 0.5f * (al + bl);
        } else {
            for (i = 0; i < g_mi_ns; i++) {
                mx += g_mi_sx[i]; mz += g_mi_sz[i]; ml += g_mi_sl[i];
            }
            mx /= (float)g_mi_ns; mz /= (float)g_mi_ns; ml /= (float)g_mi_ns;
        }
        ts2_mi_take(ts2_mi_near(mx, mz, ml), 24);
    }
    for (k = 0; k < g_mo.teleports && k < 5; k++) {
        /* a pair: one end on a tile at random, the other the furthest from it
         * (MIRRORED: the other end is the first's twin) */
        int one = ts2_mi_pickup();
        if (one < 0)
            break;
        ts2_mi_take(one, 3 + k);
        if (nh <= 0)
            ts2_mi_take(ts2_mi_far(g_mi_n - 1, 0), 3 + k);
    }
    if (g_mo.zones) {
        int z0 = g_mi_n;
        for (k = 0; k < (nh > 0 ? 2 : 4); k++)
            ts2_mi_take(ts2_mi_far(k ? z0 : g_mi_n, 1), 59);
    }
    a[0] = g_mo.guns; a[1] = g_mo.ammo; a[2] = g_mo.health; a[3] = g_mo.armour; a[4] = g_mo.powerups;
    {
        /* the pickups: Gun 1-5 and Ammo 1-5 each once, then again from the
         * first; health and armour the small ones first; two power-ups of
         * the four at random (Fewer), all four, or all four twice
         * (MIRRORED: half of each, rounded up, as the twins are the rest) */
        static const int8_t k_first[5] = { 10, 15, 26, 28, 30 };
        int pw[4] = { 30, 31, 32, 33 };
        for (k = 3; k > 0; k--) {
            int j = (int)ts2_mg_rand((uint32_t)k + 1), t = pw[k];
            pw[k] = pw[j];
            pw[j] = t;
        }
        for (k = 0; k < 5; k++) {
            int n = k_mg_amount_n[k][a[k]], kinds = k_mg_amount_kinds[k][a[k]];
            if (nh > 0)
                n = (n + 1) / 2;
            if (k == 0 && g_mo.fair && guns && n > 0) {
                float e[6];
                e[0] = ax; e[1] = az; e[2] = al;
                if (nh > 0) {
                    e[3] = -ax; e[4] = (float)g_ml.seam - az; e[5] = al;   /* the blue end: the red's twin */
                } else {
                    e[3] = bx; e[4] = bz; e[5] = bl;
                }
                ts2_mi_fair_guns(guns, n, starts_end, ends ? e : NULL);
                continue;
            }
            for (i = 0; i < n; i++) {
                int t = k == 4 ? pw[i % kinds] : k >= 2 ? k_first[k] + (n > 1 && i >= (n + 1) / 2)
                      : k_first[k] + i % 5;
                int at = ts2_mi_pickup();
                if (at < 0)
                    break;
                ts2_mi_take(at, t);
            }
        }
    }
    if (nh > 0) {
        /* MIRRORED: each item's twin, on its tile's twin (the tiles' twins
         * are after them in the same order) at the same spot of the same
         * type; red's twin blue; the bag has none */
        int n = g_mi_n;
        for (i = 0; i < n && g_mi_n < g_mi_max; i++) {
            int t = g_mi_type[i];
            if (t == 24)
                continue;
            g_mi_type[g_mi_n] = (int16_t)(t == 1 ? 2 : t == 8 ? 9 : t);
            g_mi_tile[g_mi_n] = g_mi_tile[i] + (uint32_t)nh;
            g_mi_spot[g_mi_n] = g_mi_spot[i];
            g_mi_px[g_mi_n] = -g_mi_px[i];
            g_mi_pz[g_mi_n] = (float)g_ml.seam - g_mi_pz[i];
            g_mi_tag[g_mi_n] = 0;
            g_mi_pl[g_mi_n++] = g_mi_pl[i];
        }
    }
    ts2_ms_place(guns);                 /* STORY MISSION (none on a mirrored map) */
    return g_mi_n;
}

/* STORY MISSION's chunks, as the editor writes them (sub_00116700): an
 * enemy type (2B) from the reference map's record k (built-in 001's: all
 * Unused), then the triggers (2C), actions (2D) and logic (2E), each record
 * a chunk of its own. Each returns the new length, or 0 past cap. */
static void ts2_ms_16(uint8_t *b, int v)
{
    b[0] = (uint8_t)v;
    b[1] = (uint8_t)((unsigned)v >> 8);
}

static uint32_t ts2_ms_chunk(uint8_t *buf, uint32_t len, uint32_t cap, uint32_t tag, const uint8_t *d,
                             uint32_t sz)
{
    if (!len || len + 8 + sz > cap)
        return 0;
    ts2_mg_put32(buf + len, tag);
    ts2_mg_put32(buf + len + 4, sz);
    memcpy(buf + len + 8, d, sz);
    return len + 8 + sz;
}

static uint32_t ts2_ms_put_2b(uint8_t *buf, uint32_t len, uint32_t cap, int k, const uint8_t *ref)
{
    uint8_t d[0x80];
    uint32_t sz = ts2_mg_le32(ref + 4);

    if (sz > sizeof d)
        return ts2_ms_chunk(buf, len, cap, ts2_mg_le32(ref), ref + 8, sz);
    memcpy(d, ref + 8, sz);
    if (k < g_ms.nenemy && sz >= 0x5C) {
        int n = g_ms.e[k].mode == 1 ? 2 : 1;
        memset(d, 0, 0x20);
        snprintf((char *)d, 0x20, "Enemy %d", k + 1);
        d[0x20] = (uint8_t)g_ms.e[k].mode;          /* 0 standing guard, 1 walking */
        d[0x21] = 0;
        ts2_ms_16(d + 0x22, 1);                     /* one trigger starts it: */
        memset(d + 0x24, 0, 10);                    /* trigger 0, the game started */
        memset(d + 0x2E, 0, 10);
        ts2_ms_16(d + 0x38, k + 1);                 /* its id */
        ts2_ms_16(d + 0x3A, g_ms.e[k].chr);         /* in the map's character list */
        ts2_ms_16(d + 0x3C, g_ms.e[k].gun);         /* of the map's five guns */
        ts2_ms_16(d + 0x3E, n);
        ts2_mg_put32(d + 0x40, 1);                  /* ping-pong */
        ts2_mg_put32(d + 0x44, (uint32_t)g_ms.e[k].facing);
        ts2_mg_put32(d + 0x48, 1);
        ts2_mg_put32(d + 0x4C, 1);
        ts2_mg_put32(d + 0x50, 0);
        ts2_ms_16(d + 0x54, g_ms.e[k].pad);
        ts2_ms_16(d + 0x56, g_ms.e[k].tile);
        if (n == 2) {
            ts2_ms_16(d + 0x58, g_ms.e[k].pad2);
            ts2_ms_16(d + 0x5A, g_ms.e[k].tile2);
        }
    }
    return ts2_ms_chunk(buf, len, cap, ts2_mg_le32(ref), d, sz);
}

static uint32_t ts2_ms_trigger(uint8_t *buf, uint32_t len, uint32_t cap, const char *name, int type, int own,
                               int tag, int event, int tile, int kind, int pad)
{
    uint8_t d[0x30];

    memset(d, 0, sizeof d);
    snprintf((char *)d, 0x20, "%s", name);
    ts2_ms_16(d + 0x20, type);
    ts2_ms_16(d + 0x22, own);
    ts2_ms_16(d + 0x24, tag);
    ts2_ms_16(d + 0x26, event);
    ts2_ms_16(d + 0x28, tile);
    ts2_ms_16(d + 0x2A, kind);
    ts2_ms_16(d + 0x2C, pad);
    return ts2_ms_chunk(buf, len, cap, 0x0132462Cu, d, sizeof d);
}

static uint32_t ts2_ms_put_logic(uint8_t *buf, uint32_t len, uint32_t cap)
{
    int k, j, own = 1, kill0, item0, exit0, nact = 0, act[3], nlog = 0;
    char name[32];
    uint8_t d[0xC0];

    /* the triggers: 0 the game started (as every map has), the kills, the
     * pickups, the exit's pads */
    len = ts2_ms_trigger(buf, len, cap, "", 6, 0, -1, 13, -1, -1, -1);
    kill0 = own;
    for (k = 0; k < g_ms.nenemy; k++) {
        snprintf(name, sizeof name, "Enemy %d killed", k + 1);
        len = ts2_ms_trigger(buf, len, cap, name, 3, own++, k + 1, 4, 8, 0, 0);
    }
    item0 = own;
    for (k = 0; k < g_ms.nitem; k++)
        len = ts2_ms_trigger(buf, len, cap, k_ms_item_names[g_ms.it[k].kind], 1, own++, MS_TAG_ITEM + k, 2,
                             g_ms.it[k].tile, g_ms.it[k].kind, g_ms.it[k].pad);
    exit0 = own;
    for (k = 0; k < g_ms.nexit; k++) {
        snprintf(name, sizeof name, "Exit %d", k + 1);
        len = ts2_ms_trigger(buf, len, cap, name, 4, own++, MS_TAG_EXIT, 5, g_ms.exit_tile, -1,
                             g_ms.exit_pad[k]);
    }
    /* the objectives */
    for (k = 0; k < 3; k++) {
        uint32_t n = (uint32_t)strlen(g_ms.obj[k]), sz = (0x2A + n + 1 + 15) & ~15u;
        act[k] = -1;
        if (!n || (k == 0 && !g_ms.kill_obj) || (k == 1 && !g_ms.item_obj))
            continue;
        memset(d, 0, sizeof d);
        snprintf((char *)d, 0x20, "Objective %c", 'A' + nact);
        ts2_ms_16(d + 0x20, 7);
        ts2_ms_16(d + 0x22, MS_TAG_OBJ + k);
        ts2_ms_16(d + 0x24, nact);
        ts2_ms_16(d + 0x26, 12);
        ts2_ms_16(d + 0x28, 0);
        memcpy(d + 0x2A, g_ms.obj[k], n);
        len = ts2_ms_chunk(buf, len, cap, 0x0132462Du, d, sz);
        act[k] = nact++;
    }
    /* the logic: all the kills; all the pickups; for each exit pad, it and
     * the other objectives' triggers together */
    for (k = 0; k < 2 + g_ms.nexit; k++) {
        int trig[10], nt = 0, a;
        const char *nm;
        char nmb[32];
        if (k == 0) {
            if (act[0] < 0)
                continue;
            for (j = 0; j < g_ms.nenemy; j++)
                trig[nt++] = kill0 + j;
            a = act[0];
            nm = "Kill all";
        } else if (k == 1) {
            if (act[1] < 0)
                continue;
            for (j = 0; j < g_ms.nitem; j++)
                trig[nt++] = item0 + j;
            a = act[1];
            nm = "Recover";
        } else {
            if (act[2] < 0)
                continue;
            for (j = 0; act[0] >= 0 && j < g_ms.nenemy; j++)
                trig[nt++] = kill0 + j;
            for (j = 0; act[1] >= 0 && j < g_ms.nitem; j++)
                trig[nt++] = item0 + j;
            trig[nt++] = exit0 + (k - 2);
            a = act[2];
            snprintf(nmb, sizeof nmb, "Exit %d", k - 1);
            nm = nmb;
        }
        if (nt > 10)
            return 0;
        memset(d, 0, sizeof d);
        ts2_ms_16(d, nlog);
        ts2_ms_16(d + 2, nt);
        for (j = 0; j < nt; j++)
            ts2_ms_16(d + 4 + 2 * j, trig[j]);  /* all at once (flags 0) */
        ts2_ms_16(d + 0x18, 1);
        ts2_ms_16(d + 0x1A, a);
        d[0x38] = 1;                            /* the objective completed */
        memcpy(d + 0x42, nm, strlen(nm));
        len = ts2_ms_chunk(buf, len, cap, 0x0132462Eu, d, (0x42 + (uint32_t)strlen(nm) + 1 + 15) & ~15u);
        nlog++;
    }
    return len;
}

/* A map's chunks (from the version to the end chunk, len bytes; buf has
 * room for 24 more) signed -- a CRC-32 and the kernel's HMAC-SHA1 with the
 * zero key -- and written as the save "MapMaker: <name>": its folder (named
 * from that as XAPI names it), SaveMeta.xbx, saveimage.xbx, anicemap.mkr.
 * 1 if written; the folder's guest path in folder. */
static int ts2_mg_write_save(uint8_t *buf, uint32_t len, const char *name, char *folder, size_t fn)
{
    unsigned char digest[20], key[16];
    char path[200], save[64];
    uint64_t h = 0;
    const char *c;
    FILE *f;
    int ok;

    ts2_mg_put32(buf + len, ts2_mg_crc32(buf, len));
    len += 4;
    memset(key, 0, sizeof key);
    xbox_XcHMAC(key, 16, buf, len, NULL, 0, digest);
    memcpy(buf + len, digest, 20);
    len += 20;
    snprintf(save, sizeof save, "MapMaker: %s", name);
    for (c = save; *c; c++)
        h = (h * 65536u + (uint8_t)*c) % ((1ull << 48) - 59u);
    snprintf(folder, fn, "\\Device\\Harddisk0\\Partition1\\UDATA\\4553000a\\%012llX", (unsigned long long)h);
    snprintf(path, sizeof path, "%s\\anicemap.mkr", folder);
    if (!(f = xbox_guest_fopen(path, "wb")))
        return 0;
    ok = fwrite(buf, 1, len, f) == len;
    fclose(f);
    snprintf(path, sizeof path, "%s\\SaveMeta.xbx", folder);
    if (ok && (f = xbox_guest_fopen(path, "wb")) != NULL) {
        char meta[96];
        uint8_t u[200];
        int m = snprintf(meta, sizeof meta, "Name=%s\r\n", save), j;
        if (m > 96)
            m = 96;
        u[0] = 0xFF;
        u[1] = 0xFE;
        for (j = 0; j < m; j++) {
            u[2 + 2 * j] = (uint8_t)meta[j];
            u[3 + 2 * j] = 0;
        }
        ok = fwrite(u, 1, (size_t)(2 + 2 * m), f) == (size_t)(2 + 2 * m);
        fclose(f);
    } else
        ok = 0;
    snprintf(path, sizeof path, "%s\\saveimage.xbx", folder);
    if (ok && k_ts2_mapgen.save_image && ts2_vr_ok(k_ts2_mapgen.save_image, 0x1000) &&
        (f = xbox_guest_fopen(path, "wb")) != NULL) {
        uint8_t img[0x1000];
        uint32_t k;
        for (k = 0; k < 0x1000; k++)
            img[k] = TS2_MG8(k_ts2_mapgen.save_image + k);
        fwrite(img, 1, sizeof img, f);
        fclose(f);
    }
    return ok;
}

/* ── The MapMaker tab's map lists ─────────────────────────────────────────
 *
 * Maps are saved to the Quest, exported, imported and deleted from within
 * the menu. Two lists on the MAPMAKER tab, each a name between arrows with
 * its buttons:
 *
 * (Their headings were ON THE XBOX HARD DISK and ON THE QUEST, the buttons
 * Save to Quest and Put on Xbox, until every mention of the Xbox hard drive
 * in the menus became Quest Storage. The folder's list was renamed too, so
 * the two do not both say Quest.)
 *
 *   IN QUEST STORAGE  every save named "MapMaker: ..." (the editor's
 *       maps and the generated ones). Copy to folder copies the map out as
 *       <name>.mkr; Delete (pressed twice) sets the save aside as the SAVES
 *       page deletes one, to be restored from there.
 *   IN THE MAPS FOLDER  the copies in TS2VR/Maps, in the headset's shared storage
 *       (reachable over USB; Documents\TS2VR\Maps on a PC): .mkr files, or
 *       save folders holding anicemap.mkr (a map brought from a console or
 *       another player). Put in storage writes one as a save, signed again as
 *       this port signs (the zero key: a console's own signature would not
 *       load here); Delete copy (pressed twice) removes the file.
 *
 * Read again while the VR menu is open, every two seconds and after each
 * change; acted on from the game's thread (ts2_mapgen_poll). */
#define ML_MAX 300
#ifdef _WIN32
#define ML_SEP "\\"
#else
#define ML_SEP "/"
#endif
typedef struct { char name[36]; char key[64]; int dir; } MlEntry;
static MlEntry g_mlx[ML_MAX], g_mlq[ML_MAX];
static int g_nmlx, g_nmlq, g_mlx_at, g_mlq_at;
static int g_mlx_moves, g_mlq_moves, g_mlx_keep, g_mlx_del, g_mlq_put, g_mlq_del;
static int g_mlx_keep_done, g_mlx_del_done, g_mlq_put_done, g_mlq_del_done;
static char g_mlx_text[24] = "None", g_mlq_text[24] = "None";
static char g_mlx_keep_said[16], g_mlx_del_said[16], g_mlq_put_said[16], g_mlq_del_said[16];
static char g_ml_where[24] = "TS2VR/Maps";
static char g_ml_saves[512], g_ml_lib[512];
static time_t g_mlx_armed, g_mlq_armed;

static void ts2_maplist_menu(void)
{
    /* On the SAVES page, with the game's saves (a release's menu: they were
     * MapMaker's). */
    xbox_vr_page_picker(XBOX_VR_PAGE_SAVES, "MAPMAKER MAPS", "Map", &g_mlx_moves, g_mlx_text);
    xbox_vr_page_button(XBOX_VR_PAGE_SAVES, "MAPMAKER MAPS", "Copy to folder", &g_mlx_keep, g_mlx_keep_said);
    xbox_vr_page_button(XBOX_VR_PAGE_SAVES, "MAPMAKER MAPS", "Delete map", &g_mlx_del, g_mlx_del_said);
    xbox_vr_page_picker(XBOX_VR_PAGE_SAVES, "MAPS FOLDER", "Copy", &g_mlq_moves, g_mlq_text);
    xbox_vr_page_button(XBOX_VR_PAGE_SAVES, "MAPS FOLDER", "Put in storage", &g_mlq_put, g_mlq_put_said);
    xbox_vr_page_button(XBOX_VR_PAGE_SAVES, "MAPS FOLDER", "Delete copy", &g_mlq_del, g_mlq_del_said);
    xbox_vr_page_text(XBOX_VR_PAGE_SAVES, "MAPS FOLDER", "Folder", g_ml_where);
}

/* SaveMeta.xbx's Name (UTF-16, "Name=..."), as ASCII. */
static int ts2_ml_meta_name(const char *path, char *out, size_t n)
{
    FILE *f = (FILE *)xbox_vr_files_open(path, "rb");
    uint8_t b[512];
    char line[256];
    size_t got, i, k = 0;

    if (!f)
        return 0;
    got = fread(b, 1, sizeof b, f);
    fclose(f);
    for (i = (got >= 2 && b[0] == 0xFF && b[1] == 0xFE) ? 2 : 0; i + 1 < got && k + 1 < sizeof line; i += 2) {
        unsigned c = b[i] | b[i + 1] << 8;
        if (c == '\r' || c == '\n') {
            if (k)
                break;
            continue;
        }
        line[k++] = c >= 32 && c < 127 ? (char)c : '?';
    }
    line[k] = 0;
    if (strncmp(line, "Name=", 5))
        return 0;
    snprintf(out, n, "%s", line + 5);
    return 1;
}

static int ts2_ml_by_name(const void *a, const void *b)
{
    const char *x = ((const MlEntry *)a)->name, *y = ((const MlEntry *)b)->name;
    for (; *x && *y; x++, y++) {
        int p = (*x >= 'A' && *x <= 'Z') ? *x + 32 : *x, q = (*y >= 'A' && *y <= 'Z') ? *y + 32 : *y;
        if (p != q)
            return p - q;
    }
    return (unsigned char)*x - (unsigned char)*y;
}

static void ts2_ml_xbox_each(void *ctx, const char *name, int is_dir, long long mtime)
{
    char path[640], meta[96];
    int i;

    (void)ctx;
    (void)mtime;
    if (!is_dir || strlen(name) != 12 || g_nmlx >= ML_MAX)
        return;
    for (i = 0; i < 12; i++)
        if (!((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'A' && name[i] <= 'F') ||
              (name[i] >= 'a' && name[i] <= 'f')))
            return;
    snprintf(path, sizeof path, "%s" ML_SEP "%s" ML_SEP "SaveMeta.xbx", g_ml_saves, name);
    if (!ts2_ml_meta_name(path, meta, sizeof meta) || strncmp(meta, "MapMaker: ", 10))
        return;
    snprintf(g_mlx[g_nmlx].name, sizeof g_mlx[0].name, "%s", meta + 10);
    snprintf(g_mlx[g_nmlx].key, sizeof g_mlx[0].key, "%s", name);
    g_mlx[g_nmlx++].dir = 1;
}

static void ts2_ml_quest_each(void *ctx, const char *name, int is_dir, long long mtime)
{
    size_t len = strlen(name);
    char path[640], meta[96];
    FILE *f;

    (void)ctx;
    (void)mtime;
    if (g_nmlq >= ML_MAX || name[0] == '.' || len >= sizeof g_mlq[0].key)
        return;
    if (!is_dir) {
        if (len < 5 || !ts2_mg_same_name(name + len - 4, ".mkr"))
            return;
        snprintf(g_mlq[g_nmlq].name, sizeof g_mlq[0].name, "%.*s", (int)(len - 4), name);
    } else {
        /* a save folder brought in whole: its anicemap.mkr, its SaveMeta's name */
        snprintf(path, sizeof path, "%s" ML_SEP "%s" ML_SEP "anicemap.mkr", g_ml_lib, name);
        if (!(f = (FILE *)xbox_vr_files_open(path, "rb")))
            return;
        fclose(f);
        snprintf(path, sizeof path, "%s" ML_SEP "%s" ML_SEP "SaveMeta.xbx", g_ml_lib, name);
        if (ts2_ml_meta_name(path, meta, sizeof meta) && !strncmp(meta, "MapMaker: ", 10))
            snprintf(g_mlq[g_nmlq].name, sizeof g_mlq[0].name, "%s", meta + 10);
        else
            snprintf(g_mlq[g_nmlq].name, sizeof g_mlq[0].name, "%s", name);
    }
    snprintf(g_mlq[g_nmlq].key, sizeof g_mlq[0].key, "%s", name);
    g_mlq[g_nmlq++].dir = is_dir;
}

/* Both lists read again, each kept on the map it showed if it is there. */
static void ts2_ml_scan(void)
{
    char keepx[64], keepq[64];
    int i;

    snprintf(keepx, sizeof keepx, "%s", g_nmlx ? g_mlx[g_mlx_at].key : "");
    snprintf(keepq, sizeof keepq, "%s", g_nmlq ? g_mlq[g_mlq_at].key : "");
    if (!g_ml_saves[0] && !xbox_vr_saves_dir(g_ml_saves, sizeof g_ml_saves))
        g_ml_saves[0] = 0;
    if (!g_ml_lib[0] && !xbox_vr_player_dir("TS2VR/Maps", g_ml_lib, sizeof g_ml_lib)) {
        g_ml_lib[0] = 0;
        snprintf(g_ml_where, sizeof g_ml_where, "Not available");
    } else if (g_ml_lib[0] && !strstr(g_ml_lib, "emulated") && !strstr(g_ml_lib, "Documents") &&
               !strstr(g_ml_lib, "sdcard"))
        snprintf(g_ml_where, sizeof g_ml_where, "App's TS2VR/Maps");
    g_nmlx = g_nmlq = 0;
    if (g_ml_saves[0])
        xbox_vr_files_list(g_ml_saves, ts2_ml_xbox_each, NULL);
    if (g_ml_lib[0])
        xbox_vr_files_list(g_ml_lib, ts2_ml_quest_each, NULL);
    qsort(g_mlx, (size_t)g_nmlx, sizeof g_mlx[0], ts2_ml_by_name);
    qsort(g_mlq, (size_t)g_nmlq, sizeof g_mlq[0], ts2_ml_by_name);
    g_mlx_at = g_mlq_at = 0;
    for (i = 0; i < g_nmlx; i++)
        if (!strcmp(g_mlx[i].key, keepx))
            g_mlx_at = i;
    for (i = 0; i < g_nmlq; i++)
        if (!strcmp(g_mlq[i].key, keepq))
            g_mlq_at = i;
}

static void ts2_ml_texts(void)
{
    if (g_nmlx)
        snprintf(g_mlx_text, sizeof g_mlx_text, "%s", g_mlx[g_mlx_at].name);
    else
        snprintf(g_mlx_text, sizeof g_mlx_text, "None");
    if (g_nmlq)
        snprintf(g_mlq_text, sizeof g_mlq_text, "%s", g_mlq[g_mlq_at].name);
    else
        snprintf(g_mlq_text, sizeof g_mlq_text, "None");
}

/* A whole file, malloc'd (at most max bytes); NULL if not read. */
static uint8_t *ts2_ml_read(const char *path, uint32_t max, uint32_t *size)
{
    FILE *f = (FILE *)xbox_vr_files_open(path, "rb");
    uint8_t *b;
    size_t got;

    if (!f)
        return NULL;
    if (!(b = (uint8_t *)malloc(max))) {
        fclose(f);
        return NULL;
    }
    got = fread(b, 1, max, f);
    fclose(f);
    *size = (uint32_t)got;
    return b;
}

/* Save to Quest: the map's anicemap.mkr out to the folder as <name>.mkr. */
static int ts2_ml_keep(const MlEntry *e)
{
    char from[640], to[640], safe[40];
    uint32_t size = 0;
    uint8_t *b;
    FILE *f;
    int i, ok;

    if (!g_ml_lib[0] || !g_ml_saves[0])
        return 0;
    snprintf(from, sizeof from, "%s" ML_SEP "%s" ML_SEP "anicemap.mkr", g_ml_saves, e->key);
    if (!(b = ts2_ml_read(from, 0x4000, &size)) || !size) {
        free(b);
        return 0;
    }
    for (i = 0; e->name[i] && i < (int)sizeof safe - 1; i++) {
        char c = e->name[i];
        safe[i] = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == ' ' || c == '-' || c == '_' || c == '(' || c == ')' ? c : '_';
    }
    safe[i] = 0;
    snprintf(to, sizeof to, "%s" ML_SEP "%s.mkr", g_ml_lib, safe[0] ? safe : e->key);
    ok = (f = (FILE *)xbox_vr_files_open(to, "wb")) != NULL;
    if (ok) {
        ok = fwrite(b, 1, size, f) == size;
        fclose(f);
    }
    free(b);
    fprintf(stderr, "[TS2] MapMaker maps: \"%s\" %s %s\n", e->name, ok ? "kept in" : "NOT kept in", to);
    return ok;
}

/* Put on Xbox: a kept map read, its chunks checked (the version first, the
 * end chunk where it says), signed again and written as its save; the
 * name from its settings. */
static int ts2_ml_put(const MlEntry *e, char *name, size_t name_n)
{
    static uint8_t buf[0x1FE0];
    char path[640], folder[160];
    uint32_t size = 0, o = 8, len = 0;
    uint8_t *b;
    int ok = 0, k;

    if (!g_ml_lib[0])
        return 0;
    if (e->dir)
        snprintf(path, sizeof path, "%s" ML_SEP "%s" ML_SEP "anicemap.mkr", g_ml_lib, e->key);
    else
        snprintf(path, sizeof path, "%s" ML_SEP "%s", g_ml_lib, e->key);
    if (!(b = ts2_ml_read(path, 0x4000, &size)))
        return 0;
    snprintf(name, name_n, "%s", e->name);
    if (size >= 16 && ts2_mg_le32(b) == 0x01324626u) {
        while (o + 8 <= size) {
            uint32_t tag = ts2_mg_le32(b + o), sz = ts2_mg_le32(b + o + 4);
            if ((tag & 0xFFFFFF00u) != 0x01324600u)
                break;
            if ((tag & 0xFF) == 0x29) {
                if (sz == o)
                    len = o + 8;
                break;
            }
            if (o + 8 + sz > size)
                break;
            if ((tag & 0xFF) == 0x27 && sz >= 0x62 && b[o + 8 + 0x42] >= 32) {
                for (k = 0; k < 31 && b[o + 8 + 0x42 + k]; k++)
                    name[k] = b[o + 8 + 0x42 + k] >= 32 && b[o + 8 + 0x42 + k] < 127
                              ? (char)b[o + 8 + 0x42 + k] : '?';
                name[k] = 0;
            }
            o += 8 + sz;
        }
    }
    if (len && len + 24 <= sizeof buf) {
        memcpy(buf, b, len);
        ok = ts2_mg_write_save(buf, len, name, folder, sizeof folder);
    }
    free(b);
    fprintf(stderr, "[TS2] MapMaker maps: %s %s\n", path,
            ok ? "put on the Xbox hard disk" : len ? "could not be written" : "is not a MapMaker map");
    return ok;
}

/* Each frame, while the menu is open: the lists kept fresh, the pickers
 * stepped, the buttons acted on. */
static void ts2_maplist_poll(void)
{
    static int frames, was_open;
    int open = xbox_vr_menu_is_open(), changed = 0, d;
    time_t now = time(NULL);
    char name[40];

    if (!open) {
        was_open = 0;
        return;
    }
    if (!was_open || ++frames >= 120) {
        was_open = 1;
        frames = 0;
        changed = 1;
    }
    if (g_mlx_del_said[0] && g_mlx_armed && now - g_mlx_armed > 4) {
        g_mlx_armed = 0;
        g_mlx_del_said[0] = 0;
    }
    if (g_mlq_del_said[0] && g_mlq_armed && now - g_mlq_armed > 4) {
        g_mlq_armed = 0;
        g_mlq_del_said[0] = 0;
    }
    if (changed)
        ts2_ml_scan();
    if ((d = g_mlx_moves) != 0) {
        g_mlx_moves -= d;
        if (g_nmlx)
            g_mlx_at = ((g_mlx_at + d) % g_nmlx + g_nmlx) % g_nmlx;
        g_mlx_keep_said[0] = 0;
    }
    if ((d = g_mlq_moves) != 0) {
        g_mlq_moves -= d;
        if (g_nmlq)
            g_mlq_at = ((g_mlq_at + d) % g_nmlq + g_nmlq) % g_nmlq;
        g_mlq_put_said[0] = 0;
    }
    if (g_mlx_keep != g_mlx_keep_done) {
        g_mlx_keep_done = g_mlx_keep;
        snprintf(g_mlx_keep_said, sizeof g_mlx_keep_said, "%s",
                 !g_nmlx ? "none" : ts2_ml_keep(&g_mlx[g_mlx_at]) ? "done" : "failed");
        ts2_ml_scan();
    }
    if (g_mlx_del != g_mlx_del_done) {
        g_mlx_del_done = g_mlx_del;
        if (!g_nmlx)
            snprintf(g_mlx_del_said, sizeof g_mlx_del_said, "none");
        else if (!g_mlx_armed || now - g_mlx_armed > 4) {
            g_mlx_armed = now;
            snprintf(g_mlx_del_said, sizeof g_mlx_del_said, "press again");
        } else {
            int ok = xbox_vr_saves_trash(g_mlx[g_mlx_at].key);
            fprintf(stderr, "[TS2] MapMaker maps: \"%s\" (%s) %s\n", g_mlx[g_mlx_at].name,
                    g_mlx[g_mlx_at].key, ok ? "deleted (in SAVES, Deleted)" : "NOT deleted");
            g_mlx_armed = 0;
            snprintf(g_mlx_del_said, sizeof g_mlx_del_said, "%s", ok ? "deleted" : "failed");
            ts2_ml_scan();
        }
    }
    if (g_mlq_put != g_mlq_put_done) {
        g_mlq_put_done = g_mlq_put;
        snprintf(g_mlq_put_said, sizeof g_mlq_put_said, "%s",
                 !g_nmlq ? "none" : ts2_ml_put(&g_mlq[g_mlq_at], name, sizeof name) ? "done" : "failed");
        ts2_ml_scan();
    }
    if (g_mlq_del != g_mlq_del_done) {
        g_mlq_del_done = g_mlq_del;
        if (!g_nmlq)
            snprintf(g_mlq_del_said, sizeof g_mlq_del_said, "none");
        else if (g_mlq[g_mlq_at].dir)
            snprintf(g_mlq_del_said, sizeof g_mlq_del_said, "a folder");
        else if (!g_mlq_armed || now - g_mlq_armed > 4) {
            g_mlq_armed = now;
            snprintf(g_mlq_del_said, sizeof g_mlq_del_said, "press again");
        } else {
            char path[640];
            int ok;
            snprintf(path, sizeof path, "%s" ML_SEP "%s", g_ml_lib, g_mlq[g_mlq_at].key);
            ok = xbox_vr_files_remove(path);
            fprintf(stderr, "[TS2] MapMaker maps: %s %s\n", path, ok ? "removed" : "NOT removed");
            g_mlq_armed = 0;
            snprintf(g_mlq_del_said, sizeof g_mlq_del_said, "%s", ok ? "deleted" : "failed");
            ts2_ml_scan();
        }
    }
    ts2_ml_texts();
}

/* ── A map's name ─────────────────────────────────────────────────────────
 *
 * A name reads like a map's, with plenty of variety, from the game's own
 * words as far as possible: one or two words from the game's text in the
 * language in use -- a character (Duckman Drake's), a place (Notre Dame), a
 * story item (Secret Plans) -- then a place word (town, city, country,
 * world, wasteland and the like), from the words the game's text itself uses
 * (each string read, its words kept where they are a kind of place:
 * k_mg_place_words is only the test of what counts, and the fallback for a
 * language it does not match). The same seed gives the same name; a name
 * another seed's map already has gets II, III... */
static const char *const k_mg_place_words[] = {
    "Town", "City", "Village", "Hamlet", "Metropolis", "Megacity", "Capital", "Country", "Nation",
    "Kingdom", "Empire", "Republic", "Realm", "Domain", "Dominion", "Province", "Territory",
    "Colony", "Settlement", "Frontier", "Outpost", "Base", "Station", "Spacestation", "Port",
    "Spaceport", "Harbour", "Harbor", "Docks", "Wharf", "Depot", "Warehouse", "Factory", "Foundry",
    "Refinery", "Plant", "Works", "Mill", "Mine", "Mines", "Quarry", "Reactor", "Laboratory",
    "Lab", "Labs", "Facility", "Complex", "Compound", "Site", "Camp", "Barracks", "Bunker",
    "Fortress", "Fort", "Citadel", "Castle", "Keep", "Tower", "Towers", "Spire", "Palace", "Manor",
    "Mansion", "Estate", "Hotel", "Hospital", "Asylum", "Prison", "Jail", "Vault", "Bank", "Mall",
    "Market", "Bazaar", "Arcade", "Plaza", "Square", "Streets", "Alley", "Avenue", "District",
    "Quarter", "Sector", "Zone", "Grid", "Sprawl", "Slums", "Suburbs", "Ruins", "Temple", "Shrine",
    "Chapel", "Church", "Cathedral", "Abbey", "Crypt", "Tomb", "Catacombs", "Graveyard",
    "Cemetery", "Pyramid", "Labyrinth", "Maze", "Warren", "Tunnels", "Sewers", "Sewer",
    "Underworld", "Depths", "Abyss", "Pit", "Arena", "Coliseum", "Circus", "Nightclub", "Club",
    "Saloon", "Ranch", "Farm", "Jungle", "Desert", "Wasteland", "Badlands", "Wilds", "Wilderness",
    "Swamp", "Marsh", "Valley", "Canyon", "Gorge", "Mountain", "Peak", "Island", "Coast", "Moon",
    "Planet", "World", "Galaxy", "Orbit", "Dam", "Hangar", "Scrapyard", "Junkyard", "Yard",
    "Hideout", "Lair", "Den", "Nest", "Hive", "Haven", "Sanctuary", "Hollow", "Heights", "Gardens",
    "Park", "Museum", "Library", "Academy", "School", "Embassy", "Headquarters", "Mission",
    "Ship", "Spaceship", "Train", "Mausoleum", "Chamber", "Halls", "Hall", "Court", "Yards",
};
#define MG_NPLACE ((int)(sizeof k_mg_place_words / sizeof k_mg_place_words[0]))

/* A string of the game's as a short name: letters, spaces and a few marks
 * only, at most `words` words and 18 characters; 0 if it is not one. */
static int ts2_mg_clean(const char *in, char *out, size_t n, int words)
{
    size_t k = 0;
    int w = 0, sp = 1;

    for (; *in && k + 1 < n; in++) {
        char c = *in;
        if (c == ' ') {
            if (!sp)
                out[k++] = ' ';
            sp = 1;
            continue;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '.' || c == '\''))
            return 0;
        if (sp)
            w++;
        sp = 0;
        out[k++] = c;
    }
    while (k && out[k - 1] == ' ')
        k--;
    out[k] = 0;
    return k >= 3 && k <= 18 && w >= 1 && w <= words && !*in;
}

static int ts2_mg_same_word(const char *a, size_t na, const char *b)
{
    size_t i;

    if (strlen(b) != na)
        return 0;
    for (i = 0; i < na; i++) {
        char x = a[i] >= 'A' && a[i] <= 'Z' ? (char)(a[i] + 32) : a[i];
        char y = b[i] >= 'A' && b[i] <= 'Z' ? (char)(b[i] + 32) : b[i];
        if (x != y)
            return 0;
    }
    return 1;
}

/* The place words the game's text uses: every string read, each word kept
 * that is one of k_mg_place_words (indexes into it). */
static int ts2_mg_place_pool(int *out)
{
    static uint8_t found[MG_NPLACE];
    uint32_t id;
    int n = 0, k;

    memset(found, 0, sizeof found);
    for (id = 0; id < k_ts2_mapgen.text_all; id++) {
        const char *s = ts2_vr_text(id), *p = s;
        int guard = 0;
        while (*p && guard++ < 400) {
            const char *a;
            while (*p && !((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z')))
                p++;
            a = p;
            while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z'))
                p++;
            if (p - a >= 3)
                for (k = 0; k < MG_NPLACE; k++)
                    if (!found[k] && ts2_mg_same_word(a, (size_t)(p - a), k_mg_place_words[k]))
                        found[k] = 1;
        }
    }
    for (k = 0; k < MG_NPLACE; k++)
        if (found[k])
            out[n++] = k;
    if (n < 12)                         /* another language: the list itself */
        for (n = 0, k = 0; k < MG_NPLACE; k++)
            out[n++] = k;
    return n;
}

/* A word or two from one of the game's text ranges, at random; 0 if none. */
static int ts2_mg_pick_text(const uint32_t *range, char *out, size_t n, int words)
{
    int tries;

    if (!range[1] || range[1] < range[0])
        return 0;
    for (tries = 0; tries < 40; tries++) {
        uint32_t id = range[0] + ts2_mg_rand(range[1] - range[0] + 1);
        if (ts2_mg_clean(ts2_vr_text(id), out, n, words))
            return 1;
    }
    return 0;
}

/* The folder a save of this name is in (XAPI's name for it). */
static void ts2_mg_folder(const char *name, char *folder, size_t fn)
{
    char save[64];
    uint64_t h = 0;
    const char *c;

    snprintf(save, sizeof save, "MapMaker: %s", name);
    for (c = save; *c; c++)
        h = (h * 65536u + (uint8_t)*c) % ((1ull << 48) - 59u);
    snprintf(folder, fn, "\\Device\\Harddisk0\\Partition1\\UDATA\\4553000a\\%012llX", (unsigned long long)h);
}

/* Whether a map of this name from another seed is saved already. */
static int ts2_mg_name_taken(const char *name, uint32_t seed)
{
    char folder[160], path[200], want[24];
    uint8_t b[0x400];
    size_t got, i, wl;
    FILE *f;

    ts2_mg_folder(name, folder, sizeof folder);
    snprintf(path, sizeof path, "%s\\anicemap.mkr", folder);
    if (!(f = xbox_guest_fopen(path, "rb")))
        return 0;
    got = fread(b, 1, sizeof b, f);
    fclose(f);
    wl = (size_t)snprintf(want, sizeof want, "seed %u", seed);
    for (i = 0; i + wl < got; i++)
        if (!memcmp(b + i, want, wl) && (b[i + wl] == ':' || b[i + wl] == 0))
            return 0;                   /* this seed's: made again, it replaces it */
    return 1;
}

static void ts2_mg_name(uint32_t seed, char *out, size_t n)
{
    static const char *const k_more[] = { "", " II", " III", " IV", " V", " VI", " VII" };
    int pool[MG_NPLACE], np, tries, k;
    char first[40], place[24], name[64];

    g_mg_rng = ts2_rando_hash(seed, 0x4E41u);       /* the name: its own stream */
    np = ts2_mg_place_pool(pool);
    snprintf(out, n, "Random %u", seed);
    if (g_mo.names == 4)
        return;                         /* NAME STYLE: Seed */
    for (tries = 0; tries < 30; tries++) {
        float u = ts2_mg_unit();
        int ok;
        if (g_mo.names == 1)
            u *= 0.6f;                  /* NAME STYLE: a character's */
        else if (g_mo.names == 2)
            u = 0.6f + 0.25f * u;       /* a place's */
        else if (g_mo.names == 3)
            u = 0.85f + 0.15f * u;      /* a story item's */
        snprintf(place, sizeof place, "%s", k_mg_place_words[pool[ts2_mg_rand((uint32_t)np)]]);
        if (u < 0.6f) {
            /* a character: Duckman Drake's Citadel, Robofish Reactor, Drake's... */
            ok = ts2_mg_pick_text(k_ts2_mapgen.text_chars, first, sizeof first, 2);
            if (ok && u < 0.4f) {
                const char *last = strrchr(first, ' ');
                if (last && ts2_mg_unit() < 0.5f)
                    memmove(first, last + 1, strlen(last));     /* the second name only */
                snprintf(name, sizeof name, "%s's %s", first, place);
            } else if (ok)
                snprintf(name, sizeof name, "%s %s", first, place);
        } else if (u < 0.85f) {
            /* a place: Siberia Outpost, Notre Dame Catacombs */
            ok = ts2_mg_unit() < 0.5f ? ts2_mg_pick_text(k_ts2_mapgen.text_places, first, sizeof first, 2)
                                      : ts2_mg_pick_text(k_ts2_mapgen.text_levels, first, sizeof first, 2);
            if (ok)
                snprintf(name, sizeof name, "%s %s", first, place);
        } else {
            /* a story item: Secret Plans Vault, Ransom Mines */
            ok = ts2_mg_pick_text(k_ts2_mapgen.text_items, first, sizeof first, 2);
            if (ok)
                snprintf(name, sizeof name, "%s %s", first, place);
        }
        if (!ok || strlen(name) > 27 || strstr(first, place))
            continue;
        for (k = 0; k < (int)(sizeof k_more / sizeof k_more[0]); k++) {
            char tryname[64];
            snprintf(tryname, sizeof tryname, "%s%s", name, k_more[k]);
            if (strlen(tryname) <= 31 && !ts2_mg_name_taken(tryname, seed)) {
                snprintf(out, n, "%s", tryname);
                return;
            }
        }
    }
}

/* ── The generation, step by step ─────────────────────────────────────────
 *
 * A progress bar shows the player what is being generated, and whether it
 * is complete. While the VR menu is open the game is held and none of its
 * code runs but the menu's tick (xbox_vr_set_menu_tick), so GENERATE is a
 * job of steps, one a frame, each shown for at least a third of a second on
 * the progress bar with what it is doing: the tile set read, the layout, the
 * check that every place has a way back (laid out again if not), the items,
 * lights and name, the save; then the map's name and what it is made of. */
enum { MJ_IDLE, MJ_READ, MJ_LAYOUT, MJ_CHECK, MJ_DRESS, MJ_SAVE, MJ_DONE, MJ_FAIL };
static struct {
    int stage, shown, attempt, n, nitems, set, style, floors, target;
    double since;
    uint32_t seed;
    MgPak l100, l102;
    uint8_t *ref;
    uint32_t ref_n;
    int16_t item_type[128];
    uint32_t item_tile[128], item_spot[128];
    uint16_t guns[5];
    int music;                          /* settings +0xA: a track id */
    uint32_t modes;                     /* settings +0: the modes it can be played in */
    char name[40];
} g_mj;
/* MAKE SEVERAL: which of how many this press makes. */
static int g_mg_batch_at, g_mg_batch_n;
static const char *const k_mg_style_words[5] = { "mixed", "corridors", "open areas", "maze", "rooms" };

static double ts2_mg_now(void)
{
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void ts2_mj_to(int stage, float frac, const char *text)
{
    g_mj.stage = stage;
    g_mj.shown = 0;
    g_mj.since = ts2_mg_now();
    g_mg_frac = frac;
    snprintf(g_mg_stage, sizeof g_mg_stage, "%s", text);
}

static void ts2_mj_close(void)
{
    free(g_mj.ref);
    g_mj.ref = NULL;
    ts2_mg_pak_close(&g_mj.l100);
    ts2_mg_pak_close(&g_mj.l102);
}

static void ts2_mj_fail(const char *why)
{
    fprintf(stderr, "[TS2] MapMaker randomizer: seed %u not made: %s\n", g_mj.seed, why);
    ts2_mj_close();
    ts2_mj_to(MJ_FAIL, 0.0f, "Failed");
    snprintf(g_mg_said, sizeof g_mg_said, "failed");
}

static void ts2_mj_start(uint32_t seed)
{
    ts2_mj_close();
    memset(&g_mj, 0, sizeof g_mj);
    g_mj.seed = seed;
    if (g_mg_batch_n > 1)
        snprintf(g_mg_said, sizeof g_mg_said, "%d of %d", g_mg_batch_at, g_mg_batch_n);
    else
        snprintf(g_mg_said, sizeof g_mg_said, "working");
    ts2_mj_to(MJ_READ, 0.05f, "Reading tiles");
}

/* The map's chunks built and its save written. */
static int ts2_mj_save(void)
{
    static uint8_t buf[0x1FE0];
    uint8_t *settings = NULL, *ref = g_mj.ref;
    uint32_t ref_n = g_mj.ref_n, o, len = 0, k;
    int i, t, n = g_mj.n;
    char folder[160];

    ts2_mg_put32(buf, 0x01324626u);
    ts2_mg_put32(buf + 4, 0x7Cu);
    len = 8;
    for (o = 8; o + 8 <= ref_n; ) {
        uint32_t tag = ts2_mg_le32(ref + o), sz = ts2_mg_le32(ref + o + 4);
        if ((tag & 0xFF) == 0x29 || o + 8 + sz > ref_n)
            break;
        if ((tag & 0xFF) == 0x27 && sz == 0x364)
            settings = ref + o + 8;
        o += 8 + sz;
    }
    if (!settings)
        return 0;
    ts2_mg_put32(buf + len, 0x01324627u);
    ts2_mg_put32(buf + len + 4, 0x364u);
    memcpy(buf + len + 8, settings, 0x364);
    {
        uint8_t *s = buf + len + 8;
        char desc[128];
        uint32_t modes = 0x124u, nbag = 0, red = 0, blue = 0, zones = 0;
        /* The modes it can be played in, as the editor works them out when
         * it saves (sub_00115600): 0x100 always; 0x24 with player starts;
         * 0x01 with exactly one bag (Bag Tag); 0x02 with both bag bases
         * (Capture the Bag); 0x40 with zones; 0x80 with starts when the
         * settings' +0x362 is set (it is 0 here, as in the first arena). */
        for (k = 0; k < (uint32_t)g_mj.nitems; k++) {
            nbag += g_mj.item_type[k] == 24;
            red += g_mj.item_type[k] == 8;
            blue += g_mj.item_type[k] == 9;
            zones += g_mj.item_type[k] == 59;
        }
        if (nbag == 1)
            modes |= 0x01u;
        if (red && blue)
            modes |= 0x02u;
        if (zones)
            modes |= 0x40u;
        if (g_ms.on)
            modes |= 0x80u;             /* STORY MISSION: Story in the arcade's list */
        ts2_mg_put32(s, modes);
        g_mj.modes = modes;
        ts2_mg_put32(s + 4, (uint32_t)n);
        s[8] = (uint8_t)g_mj.set;
        s[9] = 0;
        s[0xA] = (uint8_t)g_mj.music;               /* the music: a track id of MapMaker's list */
        s[0xB] = 0;
        for (k = 0; k < 5; k++) {
            s[0x24 + 2 * k] = (uint8_t)g_mj.guns[k];
            s[0x25 + 2 * k] = (uint8_t)(g_mj.guns[k] >> 8);
        }
        memset(s + 0x42, 0, 32);
        memcpy(s + 0x42, g_mj.name, strlen(g_mj.name) < 31 ? strlen(g_mj.name) : 31);
        snprintf(desc, sizeof desc, "Made by the VR randomizer, seed %u: %s, %d floor%s", g_mj.seed,
                 k_mg_style_words[g_mj.style], g_mj.floors, g_mj.floors > 1 ? "s" : "");
        memset(s + 0x62, 0, 256);
        memcpy(s + 0x62, desc, strlen(desc));
        s[0x362] = 0;
        if (g_ms.on) {
            /* the editor's Advanced mode, which a story map is made in, and
             * the mission's briefing */
            s[0x362] = 1;
            memset(s + 0x162, 0, 512);
            memcpy(s + 0x162, g_ms.brief, strlen(g_ms.brief));
        }
    }
    len += 8 + 0x364;
    {
        /* The tiles: each with the doorways no other tile faces, then its items. */
        uint32_t start = len;
        ts2_mg_put32(buf + len, 0x01324628u);
        len += 8;
        for (i = 0; i < n; i++) {
            MgDoor dd[16];
            uint32_t mask = 0, cnt = 0, j;
            int nd = ts2_mg_doors(i, dd);
            for (k = 0; k < (uint32_t)nd; k++)
                if (!ts2_mg_faced(&dd[k]))
                    mask |= 1u << k;
            for (j = 0; j < (uint32_t)g_mj.nitems; j++)
                cnt += g_mj.item_tile[j] == (uint32_t)i;
            if (len + 20 + 12 * cnt + 600 > sizeof buf)
                return 0;
            ts2_mg_put32(buf + len, (uint32_t)g_ml.t[i].type);
            buf[len + 4] = (uint8_t)(int8_t)g_ml.t[i].x;
            buf[len + 5] = (uint8_t)(int8_t)g_ml.t[i].z;
            buf[len + 6] = (uint8_t)(int8_t)g_ml.t[i].l;
            buf[len + 7] = (uint8_t)g_ml.t[i].rot;
            buf[len + 8] = (uint8_t)mask;
            buf[len + 9] = (uint8_t)(mask >> 8);
            buf[len + 10] = (uint8_t)cnt;
            buf[len + 11] = (uint8_t)(cnt >> 8);
            ts2_mg_put32(buf + len + 12, g_mg_light[i]);    /* the light: red, green, blue, 0xFF */
            buf[len + 16] = g_mg_fx[i];                     /* its effect: mode * 4 + speed */
            buf[len + 17] = g_mg_phase[i];
            buf[len + 18] = buf[len + 19] = 0;
            len += 20;
            for (j = 0; j < (uint32_t)g_mj.nitems; j++) {
                if (g_mj.item_tile[j] != (uint32_t)i)
                    continue;
                buf[len] = (uint8_t)g_mj.item_type[j];
                buf[len + 1] = (uint8_t)((uint16_t)g_mj.item_type[j] >> 8);
                buf[len + 2] = (uint8_t)g_mj.item_spot[j];
                buf[len + 3] = (uint8_t)(g_mj.item_spot[j] >> 8);
                ts2_mg_put32(buf + len + 4, 4);
                ts2_mg_put32(buf + len + 8, g_mi_tag[j]);   /* its link tag (STORY MISSION's) */
                len += 12;
            }
        }
        ts2_mg_put32(buf + start + 4, len - start - 8);
    }
    {
        /* The reference's enemy types, its trigger 0 and 2F; STORY MISSION's
         * enemies, triggers, actions and logic in their places */
        int nb = 0, logic = 0;
        for (o = 8; o + 8 <= ref_n; ) {
            uint32_t tag = ts2_mg_le32(ref + o), sz = ts2_mg_le32(ref + o + 4);
            if ((tag & 0xFF) == 0x29 || o + 8 + sz > ref_n)
                break;
            if (g_ms.on && (tag & 0xFF) == 0x2B) {
                if (!(len = ts2_ms_put_2b(buf, len, sizeof buf - 300, nb++, ref + o)))
                    return 0;
            } else if (g_ms.on && ((tag & 0xFF) == 0x2C || ((tag & 0xFF) == 0x2F && !logic))) {
                if (!logic && !(len = ts2_ms_put_logic(buf, len, sizeof buf - 300)))
                    return 0;
                logic = 1;
                if ((tag & 0xFF) == 0x2F) {
                    memcpy(buf + len, ref + o, 8 + sz);
                    len += 8 + sz;
                }
            } else if ((tag & 0xFF) == 0x2B || (tag & 0xFF) == 0x2C || (tag & 0xFF) == 0x2F) {
                if (len + 8 + sz + 8 + 24 > sizeof buf)
                    return 0;
                memcpy(buf + len, ref + o, 8 + sz);
                len += 8 + sz;
            }
            o += 8 + sz;
        }
        if (g_ms.on && !logic)
            return 0;
    }
    ts2_mg_put32(buf + len, 0x01324629u);
    ts2_mg_put32(buf + len + 4, len);
    len += 8;
    if (!ts2_mg_write_save(buf, len, g_mj.name, folder, sizeof folder))
        return 0;
    {
        int per[MG_LEVELS] = { 0 }, types = 0;
        for (i = 0; i < n; i++)
            if (g_ml.t[i].l >= 0 && g_ml.t[i].l < MG_LEVELS)
                per[g_ml.t[i].l]++;
        for (t = 0; t < 30; t++)
            types += g_ml.seen[t];
        fprintf(stderr, "[TS2] MapMaker randomizer: \"%s\" (seed %u): %s, %s, %d floor%s (%d/%d/%d "
                "tiles), %d tiles of %d types, %d items, modes 0x%X, music %d, meter %u%% %u%% %u%% "
                "%u%%, guns %u %u %u %u %u, %u bytes, in %s\n", g_mj.name, g_mj.seed,
                k_mg_themes[g_mj.set + 1], k_mg_style_words[g_mj.style], g_mj.floors,
                g_mj.floors > 1 ? "s" : "", per[0], per[1], per[2], n, types, g_mj.nitems, g_mj.modes,
                g_mj.music, g_ml.sum[0] * 100 / 2400, g_ml.sum[1] * 100 / 4400, g_ml.sum[2] * 100 / 200,
                (g_ml.sum[3] + g_ml.reserve) * 100 / 3500, g_mj.guns[0], g_mj.guns[1], g_mj.guns[2],
                g_mj.guns[3], g_mj.guns[4], len + 24, folder);
    }
    return 1;
}

/* The map just made, drawn for the MAPMAKER page (xbox_vr_page_canvas): a
 * square for each floor (the first at the top left, the second beside it,
 * the third below), north up, every tile a box in its light's colour (a
 * tile two or three floors high on each of its floors, fainter above its
 * first), its items dots inside it. */
static void ts2_mg_draw(void)
{
    static const char *const k_lit[8] = { "plain", "theme", "warm", "cold", "dim", "horror", "neon",
                                          "random" };
    int x0 = 99, x1 = -99, z0 = 99, z1 = -99, nf = 0, f, i, j, n = 0, lv;
    int slot[MG_LEVELS], cols, onfloor[MG_TILES];
    float cell, scale, span;

    g_mg_nshapes = 0;                   /* nothing drawn while it changes */
    for (f = 0; f < MG_LEVELS; f++)
        slot[f] = -1;
    for (i = 0; i < g_ml.n; i++) {
        const MgTile *tl = &g_ml.t[i];
        const MgDef *df = &g_mg_def[tl->type][tl->rot];
        x0 = tl->x < x0 ? tl->x : x0;
        z0 = tl->z < z0 ? tl->z : z0;
        x1 = tl->x + df->w > x1 ? tl->x + df->w : x1;
        z1 = tl->z + df->d > z1 ? tl->z + df->d : z1;
        for (lv = 0; lv < df->lv; lv++)
            if (tl->l + lv >= 0 && tl->l + lv < 3 && slot[tl->l + lv] < 0)
                slot[tl->l + lv] = 0;
    }
    for (f = 0; f < 3; f++)
        if (slot[f] == 0)
            slot[f] = nf++;
    if (!nf || x1 <= x0 || z1 <= z0)
        return;
    cols = nf > 1 ? 2 : 1;
    cell = 1.0f / (float)cols;
    span = (float)(x1 - x0 > z1 - z0 ? x1 - x0 : z1 - z0);
    scale = (cell - 0.06f) / span;
#define MG_SHAPE(a, b, c, d, rgb_, al, rd) do { if (n < MG_SHAPES) { XboxVrShape *sh_ = &g_mg_shapes[n++]; \
        sh_->x0 = (a); sh_->y0 = (b); sh_->x1 = (c); sh_->y1 = (d); sh_->rgb = (rgb_); sh_->alpha = (al); \
        sh_->round = (rd); } } while (0)
    for (f = 0; f < 3; f++) {
        /* each floor's ground: its square, a little inside */
        float ox, oy;
        if (slot[f] < 0)
            continue;
        ox = (float)(slot[f] % cols) * cell;
        oy = (float)(slot[f] / cols) * cell;
        MG_SHAPE(ox + 0.01f, oy + 0.01f, ox + cell - 0.01f, oy + cell - 0.01f, 0x161B26u, 0.9f, 0.015f);
    }
    for (i = 0; i < g_ml.n; i++) {
        const MgTile *tl = &g_ml.t[i];
        const MgDef *df = &g_mg_def[tl->type][tl->rot];
        uint32_t c = g_mg_light[i] >> 8;
        onfloor[i] = 0;
        for (lv = 0; lv < df->lv; lv++) {
            float ox, oy, ax, ay, bx, by;
            f = tl->l + lv;
            if (f < 0 || f >= 3 || slot[f] < 0)
                continue;
            ox = (float)(slot[f] % cols) * cell + 0.5f * (cell - span * scale);
            oy = (float)(slot[f] / cols) * cell + 0.5f * (cell - span * scale);
            ax = ox + (float)(tl->x - x0) * scale;
            ay = oy + (float)(tl->z - z0) * scale;
            bx = ax + (float)df->w * scale;
            by = ay + (float)df->d * scale;
            MG_SHAPE(ax + 0.08f * scale, ay + 0.08f * scale, bx - 0.08f * scale, by - 0.08f * scale, c,
                     lv ? 0.45f : 0.95f, 0.12f * scale);
        }
    }
    for (j = 0; j < g_mj.nitems; j++) {
        /* an item: a dot in its tile, the tile's items side by side */
        int it = g_mj.item_type[j], ti = (int)g_mj.item_tile[j], k;
        const MgTile *tl;
        const MgDef *df;
        float ox, oy, cx, cy, d = 0.32f * scale, r;
        uint32_t c;
        if (ti < 0 || ti >= g_ml.n)
            continue;
        tl = &g_ml.t[ti];
        df = &g_mg_def[tl->type][tl->rot];
        f = tl->l;
        if (f < 0 || f >= 3 || slot[f] < 0)
            continue;
        k = onfloor[ti]++;
        ox = (float)(slot[f] % cols) * cell + 0.5f * (cell - span * scale);
        oy = (float)(slot[f] / cols) * cell + 0.5f * (cell - span * scale);
        cx = ox + ((float)(tl->x - x0) + 0.5f * (float)df->w) * scale + (float)(k % 3 - 1) * d * 1.3f;
        cy = oy + ((float)(tl->z - z0) + 0.5f * (float)df->d) * scale + (float)(k / 3 % 3 - 1) * d * 1.3f;
        c = it == 0 ? 0xFFFFFFu : it == 1 || it == 8 ? 0xFF3838u : it == 2 || it == 9 ? 0x3C78FFu
          : it == 24 ? 0xFFD838u : it == 59 ? 0xB060FFu : it >= 3 && it <= 7 ? 0x30E0E0u
          : it >= 10 && it <= 19 ? 0xFF9030u : it >= 26 && it <= 29 ? 0x50E070u : 0xFF70C0u;
        r = it == 8 || it == 9 || it == 24 || it == 59 ? d * 0.75f : d * 0.5f;    /* bases, bag, zones bigger */
        MG_SHAPE(cx - r, cy - r, cx + r, cy + r, 0x000000u, 0.6f, r);
        MG_SHAPE(cx - r * 0.75f, cy - r * 0.75f, cx + r * 0.75f, cy + r * 0.75f, c, 1.0f, r * 0.75f);
    }
#undef MG_SHAPE
    if (g_mg_floor_groups > 1)
        snprintf(g_mg_caption, sizeof g_mg_caption, "%s: floors lit %s, %s%s%s", g_mj.name,
                 k_lit[g_mg_floor_preset[0] & 7], k_lit[g_mg_floor_preset[1] & 7],
                 g_mg_floor_groups > 2 ? ", " : "", g_mg_floor_groups > 2 ? k_lit[g_mg_floor_preset[2] & 7] : "");
    else
        snprintf(g_mg_caption, sizeof g_mg_caption, "%s: %d tiles, %d items", g_mj.name, g_ml.n,
                 g_mj.nitems);
    g_mg_nshapes = n;
}

/* One step of the job, if the last has been shown long enough. */
static void ts2_mj_step(void)
{
    static const int sizes[4] = { 24, 38, 54, MG_TILES };   /* Huge: as far as the meter lets it */
    int t, i, traps;

    if (g_mj.stage == MJ_IDLE || g_mj.stage == MJ_DONE || g_mj.stage == MJ_FAIL)
        return;
    if (!g_mj.shown) {
        g_mj.shown = 1;                 /* drawn once before its work */
        return;
    }
    if (ts2_mg_now() - g_mj.since < 0.35)
        return;
    switch (g_mj.stage) {
    case MJ_READ:
        if (!ts2_mg_defs()) {
            ts2_mj_fail("the tile catalogue is not there");
            return;
        }
        g_mg_rng = ts2_rando_hash(g_mj.seed, 0x4D41u);
        g_mj.set = (int)(g_mg_theme + 0.5f) - 1;
        if (g_mj.set < 0 || g_mj.set > 4)
            g_mj.set = (int)ts2_mg_rand(5);
        g_mj.style = (int)(g_mg_style + 0.5f);
        if (g_mj.style < 0 || g_mj.style > 4)
            g_mj.style = MG_MIXED;
        g_mj.floors = (int)(g_mg_floors + 0.5f);
        if (g_mj.floors < 1 || g_mj.floors > 3) {
            static const int k_floors[4] = { 1, 2, 2, 3 };
            g_mj.floors = k_floors[ts2_mg_rand(4)];
        }
        g_mj.target = sizes[g_mo.size];
        if (!ts2_mg_pak_open(&g_mj.l100, "\\Device\\CdRom0\\data\\arcade\\l_100.pak") ||
            !ts2_mg_pak_open(&g_mj.l102, "\\Device\\CdRom0\\data\\arcade\\l_102.pak") ||
            !(g_mj.ref = ts2_mg_pak_get(&g_mj.l102, "mapmaker/builtinmaps/001.dat", &g_mj.ref_n))) {
            ts2_mj_fail("the paks could not be read");
            return;
        }
        for (t = 0; t < 30; t++) {
            /* every tile type's pads in this tile set: where one can walk, its spots */
            char pn[48];
            uint32_t size = 0;
            uint8_t *pad;
            snprintf(pn, sizeof pn, "pad/data/tile%d_%u.raw", g_mj.set + 1, g_mg_def[t][0].file);
            if ((pad = ts2_mg_pak_get(&g_mj.l100, pn, &size)) != NULL) {
                ts2_mg_pad_info(t, pad, size);
                free(pad);
            } else {
                g_mg_nspot[t] = g_mg_npad[t] = g_mg_nnode[t] = g_mg_ne[t] = 0;
                for (i = 0; i < 16; i++)
                    g_mg_group[t][i] = -1;
            }
        }
        {
            char what[24];
            snprintf(what, sizeof what, "Laying out %s", k_mg_style_words[g_mj.style]);
            ts2_mj_to(MJ_LAYOUT, 0.25f, what);
        }
        return;
    case MJ_LAYOUT:
        g_mj.n = ts2_mg_layout(g_mj.style, g_mj.floors, g_mj.target);
        if (g_mj.n < 2) {
            ts2_mj_fail("no layout");
            return;
        }
        {
            char what[24];
            snprintf(what, sizeof what, "%d tiles: ways back", g_mj.n);
            ts2_mj_to(MJ_CHECK, 0.5f, what);
        }
        return;
    case MJ_CHECK:
        /* Every place with no way back joined to the map (ts2_mg_join_pits),
         * and the map laid out again (another stream) only if that cannot
         * be done: the rules allow none. Laying out again was the only
         * remedy once, and it made the tiles that have such places turn up
         * far less often than the rest. Offline, over 13,500 maps of every
         * style, floor count and tile set, the joins mend about 93 layouts
         * in a hundred that have such a place (about one layout in seven,
         * sealed bridge halls counted), every tile type is kept at 92 to 106
         * in a hundred of the times it is laid, and no map takes more than
         * 2 layouts; a few are tried a step, up to MG_TRIES. A map
         * with a place with no way back is never kept: it used to be, the
         * one with the fewest after the tries, and that is a way a pit with
         * no way out could reach a saved map. Past MG_TRIES the press
         * fails, which the odds put out of reach unless the options leave
         * no other layout. The joins add tiles and may take some away, so
         * the count is the map's own from here on (the save writes it). */
        traps = ts2_mg_join_pits();
        if (traps == 0 && g_mo.mirror)
            traps = ts2_mg_mirror_check();  /* MIRRORED: the half joined, then made whole */
        for (i = 0; traps != 0 && i < 4 && g_mj.attempt < MG_TRIES - 1; i++) {
            fprintf(stderr, "[TS2] MapMaker randomizer: seed %u: %d places with no way back that could "
                    "not be joined; made again\n", g_mj.seed, traps);
            g_mg_rng = ts2_rando_hash(g_mj.seed, 0x51E7u + (uint32_t)g_mj.attempt++);
            g_mj.n = ts2_mg_layout(g_mj.style, g_mj.floors, g_mj.target);
            traps = g_mj.n < 2 ? 1 : ts2_mg_join_pits();
            if (traps == 0 && g_mo.mirror)
                traps = ts2_mg_mirror_check();
        }
        if (g_mj.n >= 2)
            g_mj.n = g_ml.n;
        if (traps != 0 && g_mj.attempt < MG_TRIES - 1) {
            ts2_mj_to(MJ_CHECK, 0.25f + 0.25f * (float)g_mj.attempt / (float)MG_TRIES, "Laying out again");
            g_mj.since -= 0.25;         /* the next few soon */
            return;
        }
        if (g_mj.n < 2) {
            ts2_mj_fail("no layout");
            return;
        }
        if (traps != 0) {
            fprintf(stderr, "[TS2] MapMaker randomizer: seed %u: every one of %d layouts had places "
                    "with no way back (the last %d)\n", g_mj.seed, MG_TRIES, traps);
            ts2_mj_fail("no layout with a way back from everywhere");
            return;
        }
        {
            /* The layout as laid out (type x z floor turn a tile), so a map
             * someone finds wrong can be made again from its log alone. */
            char line[MG_TILES * 20 + 1];
            int len = 0;
            for (i = 0; i < g_mj.n && len < (int)sizeof line - 20; i++)
                len += snprintf(line + len, sizeof line - (size_t)len, "%s%d %d %d %d %d", i ? "; " : "",
                                g_ml.t[i].type, g_ml.t[i].x, g_ml.t[i].z, g_ml.t[i].l, g_ml.t[i].rot);
            fprintf(stderr, "[TS2] MapMaker randomizer: seed %u: layout %d of %d (%s, %d floors, %d tiles "
                    "wanted, %d kept back): %s\n", g_mj.seed, g_mj.attempt + 1, MG_TRIES,
                    k_mg_style_words[g_mj.style], g_mj.floors, g_mj.target, (int)g_ml.reserve, line);
        }
        ts2_mj_to(MJ_DRESS, 0.7f, "Items, lights, name");
        return;
    case MJ_DRESS:
        ts2_mg_lights(g_mj.set);
        for (i = 0; i < g_ml.nhalf && g_ml.nhalf + i < g_ml.n; i++) {
            /* MIRRORED: each twin lit as its tile, so neither half is darker */
            g_mg_light[g_ml.nhalf + i] = g_mg_light[i];
            g_mg_fx[g_ml.nhalf + i] = g_mg_fx[i];
            g_mg_phase[g_ml.nhalf + i] = g_mg_phase[i];
        }
        ts2_mg_guns(g_mj.guns);
        g_mg_rng = ts2_rando_hash(g_mj.seed, 0x17E3u);   /* the items: their own stream */
        g_mj.nitems = ts2_mg_items(g_mj.item_type, g_mj.item_tile, g_mj.item_spot, 128, g_mj.guns);
        if (g_ms.on && g_ms.exit_tile >= 0 && g_ms.exit_tile < g_ml.n) {
            g_mg_light[g_ms.exit_tile] = 0x30FE50u << 8 | 0xFFu;   /* STORY MISSION's exit: green, */
            g_mg_fx[g_ms.exit_tile] = 3 * 4 + 1;                    /* pulsing, medium */
            g_mg_phase[g_ms.exit_tile] = 0;
        }
        g_mj.music = 0;                 /* the track the built-in arenas have */
        if (g_mo.music && k_ts2_mapgen.music)
            g_mj.music = TS2_MG8(k_ts2_mapgen.music + 1 + ts2_mg_rand(48));     /* one of the others */
        ts2_mg_name(g_mj.seed, g_mj.name, sizeof g_mj.name);
        ts2_mj_to(MJ_SAVE, 0.85f, "Saving");
        return;
    case MJ_SAVE:
        if (!ts2_mj_save()) {
            ts2_mj_fail("not written");
            return;
        }
        ts2_mj_close();
        {
            int per[MG_LEVELS] = { 0 }, used = 0;
            for (i = 0; i < g_mj.n; i++)
                if (g_ml.t[i].l >= 0 && g_ml.t[i].l < MG_LEVELS)
                    per[g_ml.t[i].l]++;
            for (i = 0; i < MG_LEVELS; i++)
                used += per[i] > 0;
            snprintf(g_mg_last, sizeof g_mg_last, "%s", g_mj.name);
            if (g_ms.on)                /* STORY MISSION: which kind, in the room there is */
                snprintf(g_mg_made, sizeof g_mg_made, "%d tiles, %s", g_mj.n,
                         g_ms.kind == 1 ? "hunt mission" : g_ms.kind == 2 ? "fetch mission" : "hunt & fetch");
            else
                snprintf(g_mg_made, sizeof g_mg_made, "%d tiles, %d floor%s", g_mj.n, used,
                         used == 1 ? "" : "s");
        }
        if (g_mg_batch_n > 1)
            snprintf(g_mg_said, sizeof g_mg_said, "done %d of %d", g_mg_batch_at, g_mg_batch_n);
        else
            snprintf(g_mg_said, sizeof g_mg_said, "done");
        ts2_mj_to(MJ_DONE, 1.0f, "Done");
        ts2_mg_draw();
        ts2_ml_scan();                  /* the new map shown in the Xbox list */
        for (i = 0; i < g_nmlx; i++)
            if (!strcmp(g_mlx[i].name, g_mj.name)) {
                g_mlx_at = i;
                if (g_mo.keep)          /* KEEP ON QUEST: copied out as Save to Quest does */
                    fprintf(stderr, "[TS2] MapMaker randomizer: \"%s\" kept on the Quest: %s\n",
                            g_mj.name, ts2_ml_keep(&g_mlx[i]) ? "done" : "failed");
            }
        ts2_ml_scan();
        ts2_ml_texts();
        return;
    }
}

/* Each frame, and each headset frame while the VR menu holds the game (its
 * tick): the map lists kept fresh, a GENERATE press started as a job, the
 * job stepped. RECOMP_TS2_MAPGEN=1 (tests): one press, after 300 calls. */
static void ts2_mapgen_poll(void)
{
    static int frames, env = -1;
    int busy;

    if (env < 0) {
        const char *v = getenv("RECOMP_TS2_MAPGEN");
        env = v && *v && atoi(v) > 0;
    }
    if (env == 1 && ++frames == 300) {
        env = 2;
        g_mg_presses++;
    }
    if (!k_ts2_mapgen.tiles)
        return;
    ts2_maplist_poll();
    busy = g_mj.stage != MJ_IDLE && g_mj.stage != MJ_DONE && g_mj.stage != MJ_FAIL;
    if (g_mg_presses != g_mg_done) {
        g_mg_done = g_mg_presses;       /* a press while one is being made: not queued */
        if (!busy) {
            static const int k_batch[3] = { 1, 3, 5 };
            uint32_t seed;
            ts2_mg_options();           /* the rows as they are at the press */
            if (g_mg_seed_type > 0.5f)
                seed = (uint32_t)(g_mg_seed + 0.5f);    /* FIXED: the MAP SEED row's */
            else
                seed = 1000u + ts2_rando_hash((uint32_t)time(NULL) ^ (uint32_t)clock(),
                                              (uint32_t)g_mg_presses) % 999000u;
            g_mg_batch_n = k_batch[g_mo.several];
            g_mg_batch_at = 1;
            ts2_mj_start(seed);
        }
    } else if (g_mj.stage == MJ_FAIL)
        g_mg_batch_at = g_mg_batch_n;   /* MAKE SEVERAL stops at a map not made */
    else if (g_mj.stage == MJ_DONE && g_mg_batch_at < g_mg_batch_n && ts2_mg_now() - g_mj.since > 0.6) {
        /* MAKE SEVERAL: the next, from the next seed (FIXED) or a new one */
        uint32_t seed = g_mg_seed_type > 0.5f ? g_mj.seed + 1u
                      : 1000u + ts2_rando_hash(g_mj.seed, (uint32_t)g_mg_batch_at) % 999000u;
        g_mg_batch_at++;
        ts2_mj_start(seed);
    }
    ts2_mj_step();
}

/* ── VR: scenes that cut away kept in the player's own view ──────────────
 *
 * Using a phone in Chicago starts a short scene: the player is held (state
 * 9; the game reads neither stick), its own camera runs a timed sequence of
 * shots of the other end of the call (camera sub-mode 0x11, sub_00035340,
 * one sequence per booth), and the HUD draws letterbox bars. When the
 * sequence ends the camera goes back to the player's (sub_00035020, which
 * also ends state 9). In VR the call is to stay in the player's view, so
 * the sequence still runs -- its timer ends the scene --
 * and after each of its steps the camera is put back where the player's
 * own eye and view are, as the first-person camera sets it (camera_update's
 * mode 0: eye, room, forward, character, the first-person bit that hides
 * the player's own body), the bars are not drawn, and the triggers fire
 * nothing until it is over. The objective's text still shows.
 *
 * (A security camera the player looks through is another thing: state 8,
 * the console's view, the monitor's frame; it stays on the virtual screen.
 * The "framed view" once logged at a phone was Siberia's console.)
 *
 * The VR menu's DEVELOPER page, SCENES: Phones (the default), All sequences (any
 * such held scene with a timed sequence), Game camera (as the game shows
 * them). RECOMP_TS2_VR_SCENES=0/1/2 the same. */
static const char *const k_ts2_scene_names[3] = { "Phones", "All", "Game" };
static float g_ts2_vr_scenes = 0.0f;
static int g_ts2_vr_scenes_env = -1;    /* RECOMP_TS2_VR_SCENES: over the menu's kept choice */

static int ts2_vr_scene_test(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("RECOMP_TS2_VR_SCENE_TEST");     /* research: without a headset */
        on = v && *v && strcmp(v, "0") != 0;
    }
    return on;
}

static int ts2_vr_scenes_mode(void)
{
    static int read;
    if (!read) {
        const char *v = getenv("RECOMP_TS2_VR_SCENES");
        read = 1;
        if (v && *v >= '0' && *v <= '2')
            g_ts2_vr_scenes = (float)(g_ts2_vr_scenes_env = *v - '0');
        if (xbox_vr_enabled() || getenv("RECOMP_VR_MENU_PREVIEW"))
            xbox_vr_menu_choice("SCENES", &g_ts2_vr_scenes, k_ts2_scene_names, 3);
    }
    return g_ts2_vr_scenes_env >= 0 ? g_ts2_vr_scenes_env : (int)(g_ts2_vr_scenes + 0.5f);
}

static int ts2_vr_player_room_ok(uint32_t player);   /* below, with the cutscenes */

static void ts2_vr_scene_camera(void (*step)(void))
{
    static uint32_t kept_cam;           /* given the first-person bit here, its sequence still running */
    uint32_t player = ts2_vr_player();
    uint32_t cam = k_ts2_vr.camera ? TS2_MEM32(k_ts2_vr.camera) : 0;
    int mode = ts2_vr_scenes_mode(), on = 0;

    if (k_ts2_scene.level && mode != 2 && (xbox_vr_enabled() || ts2_vr_scene_test()) &&
        player && ts2_vr_player_room_ok(player) &&
        ts2_vr_ok(cam, 0x2F0) && TS2_MEM32(player + 8) == cam &&
        TS2_MEM32(player + TS2P_STATE) == 9 && TS2_MEM32(cam + 0x218) == 0x11) {
        uint32_t seq = TS2_MEM32(cam + 0x26C);
        on = mode == 1 || ts2_vr_in(k_ts2_scene.phones, seq);
        if (on && !g_ts2_vr_scene)
            fprintf(stderr, "[TS2-VR] a scene kept in the player's view: sequence %08X, level %u\n",
                    seq, TS2_MEM32(k_ts2_scene.level));
    }
    step();
    if (!on) {
        /* SCENES changed during a call: its other shots as the game has
         * them (the start of the sequence, sub_00034C90, cleared the
         * first-person bit; only the steps here set it). */
        if (kept_cam && kept_cam == cam && TS2_MEM32(cam + 0x218) == 0x11)
            TS2_MEM32(cam + 0x21C) &= ~4u;
        kept_cam = 0;
        return;
    }
    /* After the step -- even the last, which has just handed the camera
     * back (state 0): its shot is not to flash up for a frame. As
     * camera_update's first-person case sets the camera, the previous room
     * the player's too, not the cut-away's the step left there. */
    {
        uint32_t chr = TS2_MEM32(player + 0x1BC);
        int k;
        for (k = 0; k < 3; k++) {
            TS2_MEM32(cam + 0x27C + 4u * (uint32_t)k) = TS2_MEM32(player + TS2P_EYE + 4u * (uint32_t)k);
            TS2_MEM32(cam + 0x2E4 + 4u * (uint32_t)k) = TS2_MEM32(player + 0x108 + 4u * (uint32_t)k);
        }
        TS2_MEM32(cam + 0x294) = TS2_MEM32(player + 0x87C);
        TS2_MEM32(cam + 0x298) = TS2_MEM32(player + 0x87C);     /* held: no room changed */
        TS2_MEM32(cam + 0x29C) = chr;
        TS2_MEM32(cam + 0x21C) |= 4u;
    }
    kept_cam = TS2_MEM32(cam + 0x218) == 0x11 ? cam : 0;   /* 0 once the last step handed it back */
    g_ts2_vr_scene = 2;
}

/* VR: the in-engine cutscenes in the player's own view (the DEVELOPER page's
 * CUTSCENES: Screen, the default, or First person -- experimental). A
 * cutscene is camera mode 9 ([0x4B2F70]): camera_update (sub_00035930) runs
 * the keyframed camera, sub_00034520, which sets the camera's eye (+0x27C),
 * forward (+0x2E4), up (+0x304), rooms (+0x294/+0x298) and flags (+0x21C)
 * from the director's keys, and the view is built from them after. In VR
 * such a frame went to the virtual screen (ts2_vr_playing). First person:
 * the frame stays in stereo, and after each keyframe step the camera is put
 * back at the player's own eye, facing the body's heading level (the head
 * turns on top, in the eyes), in the player's room, with the first-person
 * bit that hides the player's own body -- the scene plays round where the
 * player stands; its letterbox bars are not drawn and the triggers fire
 * nothing (as a phone call kept in view, g_ts2_vr_scene). The director's
 * other shots are not seen. A level's opening (the arrival, then the flyby,
 * both mode 9) runs before the player's character is made (seen on PC with
 * RECOMP_TS2_VR_SCENE_TEST, USA Siberia: the player record there, its +0x1BC
 * not yet a pointer), so it has nowhere to stand and stays on the screen;
 * what this changes is a cutscene once the player is in play.
 * RECOMP_TS2_VR_CUTSCENES=0/1 over the menu's kept choice. */
static const char *const k_ts2_cutscene_names[2] = { "Screen", "1st person" };
static float g_ts2_vr_cutscenes = 0.0f;
static int g_ts2_vr_cutscenes_env = -1;

static int ts2_vr_cutscenes_mode(void)
{
    static int read;
    if (!read) {
        const char *v = getenv("RECOMP_TS2_VR_CUTSCENES");
        read = 1;
        if (v && (*v == '0' || *v == '1'))
            g_ts2_vr_cutscenes = (float)(g_ts2_vr_cutscenes_env = *v - '0');
        if (xbox_vr_enabled() || getenv("RECOMP_VR_MENU_PREVIEW"))
            xbox_vr_menu_choice("CUTSCENES", &g_ts2_vr_cutscenes, k_ts2_cutscene_names, 2);
    }
    return g_ts2_vr_cutscenes_env >= 0 ? g_ts2_vr_cutscenes_env : (int)(g_ts2_vr_cutscenes + 0.5f);
}

/* The player's room (+0x87C) is one the camera can be given. The camera's
 * room is an index into the level's room table (0xB0 bytes each, at
 * [0x3534D4]), and the camera code traces from it unchecked
 * (sub_00032EA0 -> sub_0001FDC0 -> sub_0001F8D0, which reads the table
 * before its own test of the index against 200). Notre Dame's opening
 * cutscene runs once the player's character is made but before its room
 * is set: +0x87C held 0x319A9391 there, and the camera's trace read far
 * past the table and faulted, every time, as the level loaded. */
static int ts2_vr_player_room_ok(uint32_t player)
{
    uint32_t room = TS2_MEM32(player + 0x87C);
    return room <= 200u;
}

/* A cutscene playing now, to be shown first person: in a level with a
 * player (its character set, its room set), in VR (or
 * RECOMP_TS2_VR_SCENE_TEST, on PC). One whose player has no room yet stays
 * on the screen, as a level's opening does. */
static int ts2_vr_cutscene_fp(void)
{
    uint32_t player;
    static int said;

    if (!k_ts2_vr.camera_mode || TS2_MEM32(k_ts2_vr.camera_mode) != 9 ||
        !(xbox_vr_enabled() || ts2_vr_scene_test()) || ts2_vr_cutscenes_mode() != 1)
        return 0;
    player = ts2_vr_player();
    if (!player || !ts2_vr_ok(TS2_MEM32(player + TS2P_CHR), 0x200))
        return 0;
    if (!ts2_vr_player_room_ok(player)) {
        if (!said++)
            fprintf(stderr, "[TS2-VR] a cutscene left on the screen: the player's room is not "
                    "set yet (%08X)\n", TS2_MEM32(player + 0x87C));
        return 0;
    }
    return 1;
}

static void ts2_vr_cutscene_camera(void (*keyframe)(void))
{
    uint32_t cam = k_ts2_vr.camera ? TS2_MEM32(k_ts2_vr.camera) : 0, player;
    float yaw, f[3];
    int k;
    static int said;

    keyframe();
    if (!ts2_vr_cutscene_fp() || !ts2_vr_ok(cam, 0x310) || ts2_cam_to_texture())
        return;
    player = ts2_vr_player();
    /* Level, along the body's heading (the head's own turn is the eyes'). */
    yaw = (g_ts2_vr_body_player == player ? g_ts2_vr_body_yaw : ts2_vr_f(player + TS2P_YAW)) *
          0.017453292f;
    f[0] = sinf(yaw);
    f[1] = 0.0f;
    f[2] = cosf(yaw);
    for (k = 0; k < 3; k++) {
        TS2_MEM32(cam + 0x27C + 4u * (uint32_t)k) = TS2_MEM32(player + TS2P_EYE + 4u * (uint32_t)k);
        TS2_MEMF(cam + 0x2E4 + 4u * (uint32_t)k) = f[k];
        TS2_MEMF(cam + 0x304 + 4u * (uint32_t)k) = k == 1 ? 1.0f : 0.0f;
    }
    TS2_MEM32(cam + 0x294) = TS2_MEM32(player + 0x87C);
    TS2_MEM32(cam + 0x298) = TS2_MEM32(player + 0x87C);
    TS2_MEM32(cam + 0x29C) = TS2_MEM32(player + TS2P_CHR);
    TS2_MEM32(cam + 0x21C) |= 4u;               /* first person: the player's own body not drawn */
    g_ts2_vr_scene = 2;                         /* no letterbox, no fire (as a phone call kept in view) */
    if (!said++)
        fprintf(stderr, "[TS2-VR] a cutscene kept in the player's view (CUTSCENES: First person)\n");
}

/* Each release's script call that shows a camera's view on the HUD for a
 * while (USA sub_00036F70(descriptor, seconds), cdecl, the caller pops 8:
 * Siberia's steam valves pass 0x2F8B28.. and 5.0), and Siberia's first
 * steam descriptor; 0 where not found. */
extern void (*const k_ts2_remote_view)(void);
extern const uint32_t k_ts2_remote_desc;

/* RECOMP_TS2_VR_REMOTE_TEST=<seconds>[,<descriptor, hex>] (research): that
 * long after a level starts, a camera's view is put on the HUD for five
 * seconds as the script does when a steam valve is turned down (Siberia's
 * first descriptor unless given; its camera is placed in Siberia, so
 * elsewhere it shows nonsense), once: the steam window without walking to
 * the valve. */
static void ts2_vr_remote_test(void)
{
    static int armed = -1, done;
    static double at, t0;
    static uint32_t desc, level_player;
    uint32_t player = ts2_vr_player();

    if (armed < 0) {
        const char *v = getenv("RECOMP_TS2_VR_REMOTE_TEST");
        armed = v && *v && k_ts2_remote_view;
        if (armed) {
            const char *c = strchr(v, ',');
            at = atof(v);
            desc = c ? (uint32_t)strtoul(c + 1, NULL, 16) : k_ts2_remote_desc;
            fprintf(stderr, "[TS2-VR] remote view test: armed, descriptor %08X, %.0f s into a "
                    "level\n", desc, at);
        }
    }
    if (!armed || done || !player || ts2_vr_current() != player)
        return;
    if (player != level_player) {
        level_player = player;
        t0 = ts2_vr_seconds();
        fprintf(stderr, "[TS2-VR] remote view test: a level's player %08X, counting\n", player);
    }
    if (ts2_vr_seconds() - t0 < at)
        return;
    done = 1;
    {
        uint32_t eax = g_eax, ecx = g_ecx, edx = g_edx, ebx = g_ebx, esi = g_esi, edi = g_edi;
        g_esp -= 4;
        TS2_MEMF(g_esp) = 5.0f;             /* seconds */
        g_esp -= 4;
        TS2_MEM32(g_esp) = desc;
        g_esp -= 4;
        TS2_MEM32(g_esp) = 0;               /* return address: none */
        k_ts2_remote_view();
        g_esp += 8;                         /* the arguments; the callee popped the return */
        g_eax = eax; g_ecx = ecx; g_edx = edx; g_ebx = ebx; g_esi = esi; g_edi = edi;
        fprintf(stderr, "[TS2-VR] remote view test: descriptor %08X shown for 5 s\n", desc);
    }
}

/* RECOMP_TS2_VR_PHONE_TEST=<seconds>[,<booth id, hex>] (research): in
 * Chicago, that long after the level starts, the call of that booth (0x66
 * unless given) is started as using it would -- the game's own start, its
 * state and camera sequence, whatever the mission's progress -- once. */
static void ts2_vr_phone_test(void)
{
    static int armed = -1, done;
    static double at;
    static uint32_t booth_id = 0x66;
    static double t0;
    static uint32_t level_player;
    uint32_t player = ts2_vr_player();

    if (armed < 0) {
        const char *v = getenv("RECOMP_TS2_VR_PHONE_TEST");
        armed = v && *v && k_ts2_scene.level && k_ts2_scene.phone_call;
        if (armed) {
            const char *c = strchr(v, ',');
            at = atof(v);
            if (c)
                booth_id = (uint32_t)strtoul(c + 1, NULL, 16);
        }
    }
    if (!armed || done || !player || ts2_vr_current() != player ||
        TS2_MEM32(k_ts2_scene.level) != k_ts2_scene.chicago)
        return;
    if (player != level_player) {
        level_player = player;
        t0 = ts2_vr_seconds();
    }
    if (ts2_vr_seconds() - t0 < at)
        return;
    done = 1;
    {
        uint32_t booth, esi = g_esi, edi = g_edi;
        g_esp -= 4;
        TS2_MEM32(g_esp) = booth_id;
        g_esp -= 4;
        TS2_MEM32(g_esp) = 0;               /* return address: none */
        k_ts2_scene.find_object();
        g_esp += 4;                         /* the argument; the callee popped the return */
        booth = g_eax;
        fprintf(stderr, "[TS2-VR] phone test: booth %02X is %08X; starting its call\n", booth_id, booth);
        if (!booth)
            return;
        g_esi = TS2_MEM32(player + 0x1BC);
        g_edi = booth;
        g_esp -= 4;
        TS2_MEM32(g_esp) = 0;
        k_ts2_scene.phone_call();
        g_esi = esi;
        g_edi = edi;
        fprintf(stderr, "[TS2-VR] phone test: player state %u, camera sub-mode %X, sequence %08X\n",
                TS2_MEM32(player + TS2P_STATE),
                TS2_MEM32(TS2_MEM32(player + 8) + 0x218), TS2_MEM32(TS2_MEM32(player + 8) + 0x26C));
    }
}

/* ---- A camera view turned by the pointer ----
 *
 * A camera the player looks through (player state 8: Siberia's security
 * consoles, the security guns) is set up by the level script's op
 * (sub_00030640 USA, given a script context whose +0x1C is the character,
 * and the camera's id in the script's (id, record) table): the camera's
 * object at character+0x124's +0x1444, the player's camera given sub-mode
 * 2, and for a gun (object type 0x239) its weapon. The view is turned in
 * process_look (sub_00148A60 USA, which the player update calls straight
 * after read_sticks below): the object's record (+0x124) holds the pitch
 * at +0x18 and the yaw at +0x20 in degrees, turned each frame by the look
 * stick times the field of view, the game's turn speeds and the ticks (a
 * gun's by 1.2 of that, other cameras' by 0.25), then the pitch clamped to
 * +0x30..+0x34 and the yaw to +0x38..+0x3C unless those are 360 apart (it
 * is kept in -180..180). A record whose +0xC is 0 or 8, or one not a gun's
 * whose flags (+8) have 2 without 0x400, is not turned. The yaw turns the
 * player's way (to the left), the pitch the other (down: the stick's
 * push is taken off it where the player's is added).
 *
 * The security guns, worked through a camera's view on a screen, turn with
 * the analogue stick, and in VR with the gun hand's pointer too (the right
 * hand, or the left in left-handed mode). The view is on the virtual
 * screen in VR (fixed in the room: kept in front of the eyes it made the
 * player sick); where the gun hand points on it turns it
 * (xbox_vr_screen_aim: no dot, since in a cinema view it is plain what to
 * do, and nothing to switch on; the gun hand's trigger still fires).
 * Where it points is taken as an angle from the middle of the view
 * (through the camera's field of view, 4:3), and the camera turns towards
 * it at three times that angle a second, at most 120 degrees a second: a
 * target kept pointed at comes to the middle and the turning stops there.
 * Nothing within 5% of the middle. Written before process_look, so the
 * stick still adds its turn and the game's own limits hold. Pointing off
 * the screen leaves the camera where it is.
 *
 * RECOMP_TS2_VR_CAM_TEST=<seconds>,<u>,<v> (research, USA): that long into
 * a level, the first camera there that turns is looked through as the
 * script's op would (whatever the mission), and the pointer is taken as at
 * u, v on the screen (0..1 from the top left) without a headset; the view's
 * angles and the camera's forward logged twice a second. */
typedef struct {
    void   (*look_through)(void);   /* the script op: (context, id) */
    uint32_t records;               /* the script's (id, record) pairs */
    uint32_t count;                 /* how many (int) */
} Ts2CamView;
extern const Ts2CamView k_ts2_cam_view;

static int   g_ts2_cam_test = -1;
static float g_ts2_cam_test_at, g_ts2_cam_test_u, g_ts2_cam_test_v;
static uint32_t g_ts2_cam_view_said;    /* the record whose view was last logged */

/* The record of the camera player 1 is looking through, if it is one the
 * game turns (above); *gun 1 for a security gun. */
static uint32_t ts2_vr_cam_record(uint32_t player, int *gun)
{
    uint32_t chr, b, obj, rec, kind, flags;

    *gun = 0;
    if (!ts2_vr_ok(player, 0x160) || TS2_MEM32(player + TS2P_STATE) != 8)
        return 0;
    chr = TS2_MEM32(player + TS2P_CHR);
    b = ts2_vr_ok(chr, 0x128) ? TS2_MEM32(chr + 0x124) : 0;
    obj = ts2_vr_ok(b, 0x1448) ? TS2_MEM32(b + 0x1444) : 0;
    rec = ts2_vr_ok(obj, 0x128) ? TS2_MEM32(obj + 0x124) : 0;
    if (!ts2_vr_ok(rec, 0x40))
        return 0;
    kind = TS2_MEM32(rec + 0xC);
    flags = TS2_MEM32(rec + 8);
    *gun = TS2_MEM32(obj + 8) == 0x239u;
    if (kind == 0 || kind == 8 || (!*gun && (flags & 2u) && !(flags & 0x400u)))
        return 0;
    return rec;
}

static int ts2_vr_cam_test_on(void)
{
    if (g_ts2_cam_test < 0) {
        const char *v = getenv("RECOMP_TS2_VR_CAM_TEST");
        g_ts2_cam_test = 0;
        if (v && *v && k_ts2_cam_view.look_through &&
            sscanf(v, "%f,%f,%f", &g_ts2_cam_test_at, &g_ts2_cam_test_u, &g_ts2_cam_test_v) == 3) {
            g_ts2_cam_test = 1;
            fprintf(stderr, "[TS2-VR] camera view test: armed, %.0f s into a level, the pointer "
                    "at %.2f,%.2f\n", (double)g_ts2_cam_test_at, (double)g_ts2_cam_test_u,
                    (double)g_ts2_cam_test_v);
        }
    }
    return g_ts2_cam_test;
}

/* A camera view by the pointer: off unless RECOMP_TS2_VR_CAM_POINT=1.
 * Turning security cameras and guns by the pointer was unreliable, so they
 * turn by the stick alone, as on the console, until it is reworked. */
static int ts2_vr_cam_point_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("RECOMP_TS2_VR_CAM_POINT");
        on = v && *v && strcmp(v, "1") == 0;
        fprintf(stderr, "[TS2-VR] camera views: turned by %s\n", on ?
                "the pointer and the stick (RECOMP_TS2_VR_CAM_POINT=1)" :
                "the stick alone (RECOMP_TS2_VR_CAM_POINT=1 adds the pointer)");
    }
    return on;
}

/* From read_sticks (below), before process_look: the camera turned towards
 * the pointer. */
static void ts2_vr_cam_point(uint32_t player)
{
    static double next_log;
    int gun, test = ts2_vr_cam_test_on();
    uint32_t rec = ts2_vr_cam_record(player, &gun), cam;
    float u, v, x, y, fov, ty, tx, ticks, dt, ax, ay, step, max;

    if (!rec) {
        g_ts2_cam_view_said = 0;
        return;
    }
    if (g_ts2_cam_view_said != rec) {
        g_ts2_cam_view_said = rec;
        fprintf(stderr, "[TS2-VR] camera view: turned by %s (record %08X%s: yaw %.1f in "
                "%.1f..%.1f, pitch %.1f in %.1f..%.1f)\n",
                !ts2_vr_cam_point_on() ? "the stick" : "the gun hand", rec, gun ? ", a gun" : "",
                (double)TS2_MEMF(rec + 0x20), (double)TS2_MEMF(rec + 0x38),
                (double)TS2_MEMF(rec + 0x3C), (double)TS2_MEMF(rec + 0x18),
                (double)TS2_MEMF(rec + 0x30), (double)TS2_MEMF(rec + 0x34));
    }
    if (!test && !ts2_vr_cam_point_on())
        return;
    if (test) {
        u = g_ts2_cam_test_u;
        v = g_ts2_cam_test_v;
    } else if (!xbox_vr_enabled() || !xbox_vr_screen_aim(&u, &v)) {
        return;
    }
    cam = k_ts2_vr.camera ? TS2_MEM32(k_ts2_vr.camera) : 0;
    fov = ts2_vr_ok(cam, 0x328) ? TS2_MEMF(cam + 0x324) : 60.0f;
    if (!(fov > 1.0f && fov < 170.0f))
        fov = 60.0f;
    ticks = k_ts2_vr.ticks ? TS2_MEMF(k_ts2_vr.ticks) : 1.0f;
    if (!(ticks > 0.0f) || ticks > 4.0f)
        return;
    dt = ticks / 60.0f;
    /* Where it points from the middle of the view, -1..1 (right, up), less
     * the middle's 5%, as angles through the camera's 4:3 view. */
    x = 2.0f * u - 1.0f;
    y = 1.0f - 2.0f * v;
    x = fabsf(x) < 0.05f ? 0.0f : (x - (x > 0.0f ? 0.05f : -0.05f)) / 0.95f;
    y = fabsf(y) < 0.05f ? 0.0f : (y - (y > 0.0f ? 0.05f : -0.05f)) / 0.95f;
    ty = tanf(fov * 0.5f * 3.14159265f / 180.0f);
    tx = ty * (4.0f / 3.0f);
    ax = atanf(x * tx) * 57.29578f;
    ay = atanf(y * ty) * 57.29578f;
    max = 120.0f * dt;
    step = 3.0f * ax * dt;
    if (step > max) step = max;
    if (step < -max) step = -max;
    TS2_MEMF(rec + 0x20) -= step;           /* to the right: the yaw down */
    step = 3.0f * ay * dt;
    if (step > max) step = max;
    if (step < -max) step = -max;
    TS2_MEMF(rec + 0x18) -= step;           /* up: the camera's pitch down */
    if (test && ts2_vr_seconds() >= next_log) {
        float f[3] = { 0.0f, 0.0f, 0.0f };
        int k;
        next_log = ts2_vr_seconds() + 0.5;
        if (ts2_vr_ok(cam, 0x2F0))
            for (k = 0; k < 3; k++)
                f[k] = TS2_MEMF(cam + 0x2E4 + 4u * (uint32_t)k);
        fprintf(stderr, "[TS2-VR] camera view test: yaw %.2f pitch %.2f (turning %.1f, %.1f a "
                "second), fov %.1f, the camera's forward %.3f %.3f %.3f\n",
                (double)TS2_MEMF(rec + 0x20), (double)TS2_MEMF(rec + 0x18),
                (double)(3.0f * ax), (double)(3.0f * ay), (double)fov,
                (double)f[0], (double)f[1], (double)f[2]);
    }
}

/* The test's start (RECOMP_TS2_VR_CAM_TEST, above): run after the player
 * update. */
static void ts2_vr_cam_test(void)
{
    static int done;
    static double t0;
    static uint32_t level_player;
    uint32_t player = ts2_vr_player(), i, n, chr, id = 0, rec = 0;

    if (!ts2_vr_cam_test_on() || done || !player || ts2_vr_current() != player)
        return;
    if (player != level_player) {
        level_player = player;
        t0 = ts2_vr_seconds();
    }
    if (ts2_vr_seconds() - t0 < g_ts2_cam_test_at || TS2_MEM32(player + TS2P_STATE) != 0)
        return;
    done = 1;
    n = TS2_MEM32(k_ts2_cam_view.count);
    for (i = 0; i < n && i < 4096u && !rec; i++) {
        uint32_t r = TS2_MEM32(k_ts2_cam_view.records + 8u * i + 4u);
        uint32_t obj = ts2_vr_ok(r, 4) ? TS2_MEM32(r) : 0;
        uint32_t cr = ts2_vr_ok(obj, 0x128) ? TS2_MEM32(obj + 0x124) : 0;
        if (ts2_vr_ok(cr, 0x40)) {
            uint32_t kind = TS2_MEM32(cr + 0xC), flags = TS2_MEM32(cr + 8);
            int gun = TS2_MEM32(obj + 8) == 0x239u;
            if (kind != 0 && kind != 8 && (gun || !(flags & 2u) || (flags & 0x400u)) &&
                (TS2_MEM32(obj + 8) == 0x239u || TS2_MEM32(obj + 8) == 0x43Fu)) {
                id = TS2_MEM32(k_ts2_cam_view.records + 8u * i);
                rec = r;
                fprintf(stderr, "[TS2-VR] camera view test: record %u, id %08X, object %08X type "
                        "%03X, camera %08X (+0xC %u, flags %08X)\n", i, id, obj,
                        TS2_MEM32(obj + 8), cr, kind, flags);
            }
        }
    }
    chr = TS2_MEM32(player + TS2P_CHR);
    if (!rec) {
        fprintf(stderr, "[TS2-VR] camera view test: no camera that turns among %u records\n", n);
        return;
    }
    {
        uint32_t eax = g_eax, ecx = g_ecx, edx = g_edx, ebx = g_ebx, esi = g_esi, edi = g_edi;
        uint32_t ctx, k;
        g_esp -= 0x80;                      /* the script context: +0x1C the character */
        ctx = g_esp;
        for (k = 0; k < 0x80u; k += 4)
            TS2_MEM32(ctx + k) = 0;
        TS2_MEM32(ctx + 0x1C) = chr;
        g_esp -= 4;
        TS2_MEM32(g_esp) = id;
        g_esp -= 4;
        TS2_MEM32(g_esp) = ctx;
        g_esp -= 4;
        TS2_MEM32(g_esp) = 0;               /* return address: none */
        k_ts2_cam_view.look_through();
        g_esp += 8 + 0x80;                  /* the arguments and the context; the callee popped the return */
        g_eax = eax; g_ecx = ecx; g_edx = edx; g_ebx = ebx; g_esi = esi; g_edi = edi;
        fprintf(stderr, "[TS2-VR] camera view test: looking through it, player state %u\n",
                TS2_MEM32(player + TS2P_STATE));
    }
}

/* Steps move you: the body follows the head, so the view cannot be put
 * inside walls and buildings. The walk step sub_00144EB0(out, ?, side,
 * side_dir, fwd_dir, forward), called by the player update in the normal
 * movement state (returning to the site given), builds out = feet +
 * forward * fwd_dir + side * side_dir (+ the player's +0x13C push), each a
 * level (x, z) pair -- fwd_dir (sin yaw, cos yaw), side_dir its right
 * (-cos yaw, sin yaw) -- after scaling the pair down to the stance's speed
 * for the frame, then moves the feet there through the level's walls
 * (sub_00121710, sub_00121220). Player 1's step gets the head's step across
 * the room added (xbox_vr_take_head_step, in the camera's axes, which are
 * the player's: the view's yaw is the head's), laid onto the game's own two
 * directions, so the game's walls stop the head as they stop the stick and
 * the toolkit keeps the eyes over the camera. Only while the game is
 * running (ticks this frame); in other movement states (ladders, turrets,
 * vehicles), cutscenes and menus the head moves freely about the player as
 * before, and the first step after is held to one frame's walk like any
 * other. */
static void ts2_vr_walk(void (*walk)(void), uint32_t site)
{
    uint32_t p = ts2_vr_current();
    uint32_t sdir = TS2_MEM32(g_esp + 0x10), fdir = TS2_MEM32(g_esp + 0x14);
    float st[2], t = k_ts2_vr.ticks ? TS2_MEMF(k_ts2_vr.ticks) : 0.0f;

    if (TS2_MEM32(g_esp) == site && p && p == ts2_vr_player() && t > 0.0f && ts2_vr_ok(sdir, 8) &&
        ts2_vr_ok(fdir, 8) && xbox_vr_take_head_step(st)) {
        float fx = TS2_MEMF(fdir), fz = TS2_MEMF(fdir + 4);
        float wx = st[0] * -fz + st[1] * fx, wz = st[0] * fx + st[1] * fz;     /* right is (-fz, fx) */

        TS2_MEMF(g_esp + 0x0C) += wx * TS2_MEMF(sdir) + wz * TS2_MEMF(sdir + 4);
        TS2_MEMF(g_esp + 0x18) += wx * fx + wz * fz;
    }
    walk();
}

/* The game's two stick readings for a player, before stick_look sees them:
 * look (x, y) and move (x, y), each -1..1, filled by read_sticks
 * (sub_00148160 in USA; actions 0x20/0x21 look, 0x1E/0x1F move, and in aim
 * mode 0x26/0x27 move the crosshair instead). With the view driven from
 * outside, the look reading is zeroed: no stick turning and no crosshair
 * drift in aim mode, while walking still works. */
static void ts2_vr_sticks(void (*read_sticks)(void))
{
    uint32_t look = TS2_MEM32(g_esp + 4);
    uint32_t move = TS2_MEM32(g_esp + 8);  /* read here: read_sticks' ret moves g_esp */
    uint32_t player = ts2_vr_current();

    read_sticks();
    if ((ts2_vr_view_mode() || ts2_vr_live(player)) && player == ts2_vr_player() &&
        ts2_vr_ok(look, 8)) {
        TS2_MEMF(look) = 0.0f;
        TS2_MEMF(look + 4) = 0.0f;
    }
    if (player && player == ts2_vr_player())
        ts2_vr_cam_point(player);           /* a camera view: turned by the pointer */
    if (g_ts2_play_move_now > 1.0f && player == ts2_vr_player()) {
        /* GAMEPLAY's MOVE SPEED above 1: the sideways step has a speed of
         * its own (a table), so the stick's sideways part is scaled. */
        if (ts2_vr_ok(move, 8))
            TS2_MEMF(move) *= g_ts2_play_move_now;
    }
}

/* ---- 3. Aim ----
 *
 * RECOMP_TS2_VR_AIM=<degrees>  test: every shot goes <degrees> to the
 *                              right of the view, through the game's own
 *                              shot code
 *
 * aim_update (sub_00144890 in USA) runs once a frame in the player update:
 * it picks the crosshair (the auto-aim target, or in aim mode the
 * crosshair the stick moves), smooths it into player+0x894/+0x898 (-1..1
 * of the view), turns it into a direction through the camera (forward +
 * x * tan(fovx/2) * right + y * tan(fovy/2) * up) at arms+0x1394, and in
 * aim mode traces that ray from the eye into player+0x8C4 with +0x8C0 =
 * hit. A shot then leaves the muzzle towards the hit point when there is
 * one, else along arms+0x1394 (fire, sub_000B0670). So the shot ray is
 * replaced after aim_update: direction written, hit point dropped. */
static float g_ts2_vr_aim_deg;
static int   g_ts2_vr_aim = -1;

/* A controller's ray, given in the camera's axes (x right, y up, z
 * forward: xbox_vr_hand_aim), turned into the world through the player's
 * own up and forward (+0x124, +0x108) and the right they make, which the
 * head view made the camera's, and made the way the next shot goes
 * (arms+0x1394).
 * The aim-mode hit point is dropped, so the shot goes along it from the
 * muzzle. */
static void ts2_vr_point_aim(uint32_t player, uint32_t arms, int vr_hand)
{
    float o[3], d[3], f[3], u[3], r[3];
    int k;

    if (!xbox_vr_hand_aim(vr_hand, o, d))
        return;
    /* The view's right is forward x up. Not player+0x130: measured
     * (Windows, RECOMP_TS2_VR_TRACE axes line) facing yaw 180 it is
     * (-1, 0, 0) with forward (0, 0, -1) and up (0, 1, 0), which is the
     * view's left, so a controller turned right shot left. */
    for (k = 0; k < 3; k++) {
        f[k] = ts2_vr_f(player + TS2P_FORWARD + 4 * k);
        u[k] = ts2_vr_f(player + 0x124 + 4 * k);
    }
    r[0] = f[1] * u[2] - f[2] * u[1];
    r[1] = f[2] * u[0] - f[0] * u[2];
    r[2] = f[0] * u[1] - f[1] * u[0];
    for (k = 0; k < 3; k++)
        TS2_MEMF(arms + TS2A_AIM_DIR + 4 * k) = d[0] * r[k] + d[1] * u[k] + d[2] * f[k];
    TS2_MEM32(player + TS2P_AIM_HIT) = 0;
}

static void ts2_vr_aim(void (*aim_update)(void))
{
    uint32_t player = ts2_vr_current(), arms;

    aim_update();
    if (ts2_vr_live(player) && (arms = ts2_vr_arms(player)) != 0) {
        /* The main gun's hand by default; each shot is re-aimed by the hand
         * that fires it (ts2_vr_fire), for the second gun of a pair. */
        ts2_vr_point_aim(player, arms, XBOX_VR_HAND_RIGHT);
        return;
    }
    if (g_ts2_vr_aim < 0) {
        const char *v = getenv("RECOMP_TS2_VR_AIM");

        g_ts2_vr_aim = (k_ts2_vr.players && v && *v) ? 1 : 0;
        g_ts2_vr_aim_deg = g_ts2_vr_aim ? (float)atof(v) : 0.0f;
    }
    if (!g_ts2_vr_aim || !player || player != ts2_vr_player() || !(arms = ts2_vr_arms(player)))
        return;
    {
        /* The view's forward, turned by the offset about the world's up
         * (yaw grows to the left, so right is minus). */
        float fx = ts2_vr_f(player + TS2P_FORWARD), fy = ts2_vr_f(player + TS2P_FORWARD + 4);
        float fz = ts2_vr_f(player + TS2P_FORWARD + 8);
        float a = -g_ts2_vr_aim_deg * 0.017453293f, c = (float)cos(a), s = (float)sin(a);

        TS2_MEMF(arms + TS2A_AIM_DIR)     = fx * c + fz * s;
        TS2_MEMF(arms + TS2A_AIM_DIR + 4) = fy;
        TS2_MEMF(arms + TS2A_AIM_DIR + 8) = -fx * s + fz * c;
        TS2_MEM32(player + TS2P_AIM_HIT) = 0;
    }
}

/* ---- 4. Fire ----
 *
 * fire (sub_000B0670 in USA): one call per shot, per hand. eax is the hand
 * (player+0x1D4 or +0x528), the first argument the gun slot (arms+0xD0 or
 * +0x408), whose +0x30 is the weapon. It sets hand+0x54 (the fired pulse
 * the HUD and the animations read), spins the muzzle flash, then sends one
 * projectile per pellet. The hook to hang haptics and recoil on. */
static int ts2_vr_kind(const char *name);

/* SHOT SPREAD for this gun: AUTO keeps the game's own spread (the hip's)
 * for most guns, which are meant to scatter, and gives the precise ones --
 * pistols, and guns with a scope (a zoom range) -- the aimed tenth. */
static int ts2_vr_spread_for(uint32_t player, uint32_t gun)
{
    int how = xbox_vr_shot_spread(), w;
    uint32_t arms;

    if (how != XBOX_VR_SPREAD_AUTO)
        return how;
    w = ts2_vr_ok(gun, 0x40) ? (int)TS2_MEM32(gun + TS2G_WEAPON) : -1;
    if (w >= 0 && w < 64 && k_ts2_vr.weapons) {
        uint32_t at = k_ts2_vr.weapons + 0x240u * (uint32_t)w;
        float lo = TS2_MEMF(at + 0x58), hi = TS2_MEMF(at + 0x5C);
        if (lo > hi) { float t = lo; lo = hi; hi = t; }
        if (hi - lo > 0.5f && lo > 0.5f && hi < 59.5f)
            return XBOX_VR_SPREAD_AIMED;            /* a scope */
    }
    arms = player ? ts2_vr_arms(player) : 0;
    if (arms && ts2_vr_kind(ts2_vr_slot_name(TS2_MEM32(arms + TS2A_SLOT_HELD))) == XBOX_VR_WHEEL_PISTOLS)
        return XBOX_VR_SPREAD_AIMED;
    return XBOX_VR_SPREAD_GAME;
}

static float g_ts2_vr_muzzle[64][3];
static unsigned char g_ts2_vr_muzzle_set[64];
static uint32_t g_ts2_vr_muzzle_key[64];    /* the weapon's model id it was learned for */
static int ts2_vr_vm_point(uint32_t player, int h, float p[3]);

/* ---- Muzzles kept between runs ----
 *
 * Where a weapon's shots leave its first-person model is known only once
 * it has fired (ts2_vr_shot), and the laser sight needs it from the start:
 * before, it started where the game puts the model, at the grip, and ran
 * along the stock over the gun. So each muzzle learned is kept in
 * vr_muzzles.conf in the user folder, by the weapon's model id (its
 * record's +0), so a file kept from another release or a changed table is
 * not misread by weapon id. */
#define TS2_MUZZLE_KEEP 128
static struct { uint32_t key; float v[3]; } g_ts2_muzzles[TS2_MUZZLE_KEEP];
static int g_ts2_muzzles_n = -1;
extern int recomp_config_user_dir(char *out, size_t n);

static uint32_t ts2_weapon_key(int w)
{
    uint32_t k;
    if (w < 0 || w >= 64 || !k_ts2_vr.weapons)
        return 0;
    k = TS2_MEM32(k_ts2_vr.weapons + 0x240u * (uint32_t)w);
    return k == 0xFFFFFFFFu ? 0 : k;
}

static int ts2_muzzles_path(char *out, size_t n)
{
    char dir[512];
    if (!recomp_config_user_dir(dir, sizeof dir) || !dir[0])
        return 0;
    /* vr_muzzles2: the first file was also written from the left
     * gun of a pair, whose model is placed mirrored, and may hold a muzzle
     * a gun's width to the side. */
    snprintf(out, n, "%s/vr_muzzles2.conf", dir);
    return 1;
}

static void ts2_muzzles_load(void)
{
    char path[600], line[128];
    FILE *f;

    if (g_ts2_muzzles_n >= 0)
        return;
    if (!ts2_muzzles_path(path, sizeof path))
        return;                         /* the user folder is not known yet: try again later */
    g_ts2_muzzles_n = 0;
    if (!(f = fopen(path, "r")))
        return;
    while (fgets(line, sizeof line, f) && g_ts2_muzzles_n < TS2_MUZZLE_KEEP) {
        unsigned key;
        float x, y, z;
        if (sscanf(line, "%x %f %f %f", &key, &x, &y, &z) == 4 && key) {
            g_ts2_muzzles[g_ts2_muzzles_n].key = key;
            g_ts2_muzzles[g_ts2_muzzles_n].v[0] = x;
            g_ts2_muzzles[g_ts2_muzzles_n].v[1] = y;
            g_ts2_muzzles[g_ts2_muzzles_n].v[2] = z;
            g_ts2_muzzles_n++;
        }
    }
    fclose(f);
    fprintf(stderr, "[TS2-VR] %d weapons' muzzles kept from before (%s)\n", g_ts2_muzzles_n, path);
}

static void ts2_muzzle_keep(int w, const float v[3])
{
    uint32_t key = ts2_weapon_key(w);
    char path[600];
    FILE *f;
    int i;

    ts2_muzzles_load();
    if (!key || g_ts2_muzzles_n < 0)
        return;
    for (i = 0; i < g_ts2_muzzles_n && g_ts2_muzzles[i].key != key; i++)
        ;
    if (i < g_ts2_muzzles_n) {
        float dx = g_ts2_muzzles[i].v[0] - v[0], dy = g_ts2_muzzles[i].v[1] - v[1];
        float dz = g_ts2_muzzles[i].v[2] - v[2];
        if (dx * dx + dy * dy + dz * dz < 0.02f * 0.02f)
            return;                     /* as kept, near enough */
    } else if (g_ts2_muzzles_n < TS2_MUZZLE_KEEP) {
        g_ts2_muzzles_n++;
    } else {
        return;
    }
    g_ts2_muzzles[i].key = key;
    memcpy(g_ts2_muzzles[i].v, v, sizeof g_ts2_muzzles[i].v);
    if (!ts2_muzzles_path(path, sizeof path) || !(f = fopen(path, "w")))
        return;
    fprintf(f, "# Where each weapon's shots leave its model, by its text id (split2-recomp VR).\n");
    for (i = 0; i < g_ts2_muzzles_n; i++)
        fprintf(f, "%x %.4f %.4f %.4f\n", g_ts2_muzzles[i].key, (double)g_ts2_muzzles[i].v[0],
                (double)g_ts2_muzzles[i].v[1], (double)g_ts2_muzzles[i].v[2]);
    fclose(f);
}

/* Weapon w's muzzle: learned in this run for the weapon it now is, else
 * kept from another. */
static int ts2_muzzle_of(int w, float v[3])
{
    uint32_t key = ts2_weapon_key(w);
    int i;

    if (w < 0 || w >= 64)
        return 0;
    if (g_ts2_vr_muzzle_set[w] && g_ts2_vr_muzzle_key[w] == key) {
        memcpy(v, g_ts2_vr_muzzle[w], 3 * sizeof(float));
        return 1;
    }
    ts2_muzzles_load();
    for (i = 0; key && i < g_ts2_muzzles_n; i++)
        if (g_ts2_muzzles[i].key == key) {
            memcpy(v, g_ts2_muzzles[i].v, 3 * sizeof(float));
            memcpy(g_ts2_vr_muzzle[w], v, 3 * sizeof(float));
            g_ts2_vr_muzzle_set[w] = 1;
            g_ts2_vr_muzzle_key[w] = key;
            return 1;
        }
    return 0;
}

static void ts2_vr_fire(void (*fire)(void))
{
    uint32_t hand = g_eax, gun = TS2_MEM32(g_esp + 4);
    uint32_t player = ts2_vr_player();


    /* Dual guns: the game fires the pair alternately along one shared aim
     * direction. In VR each shot goes where the hand that fired it points:
     * hand 0 (the second gun) is the left controller, hand 1 the right.
     * Re-aimed just before the shot leaves; the next frame's aim update
     * puts the main gun's ray back. */
    if (player && ts2_vr_live(player) && (hand == player + TS2P_HAND0 || hand == player + TS2P_HAND1)) {
        uint32_t arms = ts2_vr_arms(player);
        if (arms)
            ts2_vr_point_aim(player, arms, hand == player + TS2P_HAND0 ? XBOX_VR_HAND_LEFT
                                                                       : XBOX_VR_HAND_RIGHT);
    }
    {
        {
            /* Spread: each shot is sent its weapon's random spread off the
             * aim (fire: +/- the fire mode's +0x20 along the view's right
             * and up), a tenth of it while the game's aim mode is on --
             * except for a weapon whose fire mode's flags have 2, which
             * keeps its spread (the shotgun's pellets). VR has no aim mode;
             * the GUN page's SHOT SPREAD gives the aimed tenth (AIMED, the
             * default), the hip's whole (GAME) or none (NONE). The fire
             * mode is weapons + 0x240 * weapon + 0x60 + 0xB0 * hand+0x48. */
            uint32_t rec = 0;
            float spread = 0.0f;
            int how = ts2_vr_spread_for(player, gun);

            if (player && ts2_vr_live(player) && k_ts2_vr.weapons && how != XBOX_VR_SPREAD_GAME &&
                (hand == player + TS2P_HAND0 || hand == player + TS2P_HAND1) && ts2_vr_ok(gun, 0x40)) {
                int weapon = (int)TS2_MEM32(gun + TS2G_WEAPON);
                uint32_t mode = TS2_MEM32(hand + 0x48);

                if (weapon >= 0 && weapon < 64 && mode < 2) {
                    rec = k_ts2_vr.weapons + 0x240u * (uint32_t)weapon + 0x60u + 0xB0u * mode;
                    if (ts2_vr_ok(rec, 0x24) && !(TS2_MEM32(rec) & 2u)) {
                        spread = TS2_MEMF(rec + 0x20);
                        TS2_MEMF(rec + 0x20) = how == XBOX_VR_SPREAD_NONE ? 0.0f : spread * 0.1f;
                    } else {
                        rec = 0;
                    }
                }
            }
            fire();
            if (rec)
                TS2_MEMF(rec + 0x20) = spread;
        }
    }
    if (xbox_vr_active() && player && (hand == player + TS2P_HAND0 || hand == player + TS2P_HAND1)) {
        /* Hand 1 is the main gun, held in the right hand; hand 0 the second.
         * The kick by the gun's size: its muzzle's distance from where its
         * model sits (a pistol's ~0.3 units, a rifle's or launcher's a metre
         * and more), so a pistol taps and a rocket launcher thumps. */
        int w = ts2_vr_ok(gun, 0x40) ? (int)TS2_MEM32(gun + TS2G_WEAPON) : -1;
        float kick = 0.6f, p[3];
        if (w >= 0 && w < 64 && g_ts2_vr_muzzle_set[w] && ts2_vr_vm_point(player, 1, p)) {
            float dx = g_ts2_vr_muzzle[w][0] - p[0], dy = g_ts2_vr_muzzle[w][1] - p[1];
            float dz = g_ts2_vr_muzzle[w][2] - p[2], len = sqrtf(dx * dx + dy * dy + dz * dz);
            kick = len / 1.2f;
            kick = kick < 0.3f ? 0.3f : kick > 1.0f ? 1.0f : kick;
        }
        xbox_vr_gun_fired(hand == player + TS2P_HAND1 ? XBOX_VR_HAND_RIGHT : XBOX_VR_HAND_LEFT, kick);
    }
    if (ts2_hap_on() && player && (hand == player + TS2P_HAND0 || hand == player + TS2P_HAND1))
        ts2_hap_shot(player, hand, gun);
    if (ts2_vr_trace() && player && (hand == player + TS2P_HAND0 || hand == player + TS2P_HAND1)) {
        int weapon = ts2_vr_ok(gun, 0x40) ? (int)TS2_MEM32(gun + TS2G_WEAPON) : -1;

        uint32_t arms = ts2_vr_arms(player);
        uint32_t slot = arms ? TS2_MEM32(arms + TS2A_SLOT_HELD) : 0;

        fprintf(stderr, "[TS2-VR] %.3f fire hand %d weapon %d (slot %u, %s) pulse %u\n",
                ts2_vr_seconds(), hand == player + TS2P_HAND0 ? 0 : 1, weapon, slot,
                ts2_vr_slot_name(slot), TS2_MEM32(hand + 0x54));
    }
}

/* spawn_shot (sub_000AC650 in USA): one projectile or bullet; its fifth
 * argument points at the direction. Traced only, to check the aim hook. */
/* The game's muzzle for each weapon, in the view's space (x right, y up,
 * z back): where its first-person gun's muzzle is, seen at its shots
 * (ts2_vr_shot). The scope's view starts there (ts2_vr_scope). */

/* A world point in the game's view (eye at player+TS2P_EYE, forward
 * +TS2P_FORWARD, up +0x124) moved to where the VR hand holds the gun:
 * through the view's space and xbox_vr_gun_point. v gets the view-space
 * point before the move. */
static int ts2_vr_to_hand(uint32_t player, int vr_hand, const float in[3], float out[3], float v[3])
{
    float e[3], fw[3], up[3], rt[3], w[3];
    int k;

    for (k = 0; k < 3; k++) {
        e[k] = TS2_MEMF(player + TS2P_EYE + 4u * (uint32_t)k);
        fw[k] = TS2_MEMF(player + TS2P_FORWARD + 4u * (uint32_t)k);
        up[k] = TS2_MEMF(player + 0x124 + 4u * (uint32_t)k);
    }
    rt[0] = fw[1] * up[2] - fw[2] * up[1];
    rt[1] = fw[2] * up[0] - fw[0] * up[2];
    rt[2] = fw[0] * up[1] - fw[1] * up[0];
    v[0] = v[1] = v[2] = 0.0f;
    for (k = 0; k < 3; k++) {
        v[0] += (in[k] - e[k]) * rt[k];
        v[1] += (in[k] - e[k]) * up[k];
        v[2] -= (in[k] - e[k]) * fw[k];
    }
    if (!xbox_vr_gun_point(vr_hand, v, w))
        return 0;
    for (k = 0; k < 3; k++)
        out[k] = e[k] + w[0] * rt[k] + w[1] * up[k] - w[2] * fw[k];
    return 1;
}

static int ts2_muzzle_any_hand(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("RECOMP_TS2_VR_MUZZLE_ANY_HAND");
        on = v && *v == '1';
    }
    return on;
}

/* ── VR: thrown weapons thrown by the arm ─────────────────────────────────
 *
 * The mines, TNT and the brick thrown as an arm throws them. In the weapon
 * table (USA 0x2C3468, 0x240 each) a thrown weapon has +8 bit 0x80 and a
 * first fire mode (+0x60) that makes something (+0x64): the proximity,
 * remote and timed mines (19, 20, 21; slots 24-26), TNT (22, slot 27) and
 * the brick (26, slot 34); gun powder (37) makes nothing. fire sends it
 * through spawn_shot (sub_000AC650, ts2_vr_shot) to the object
 * maker sub_00029DA0 (k_ts2_vr_throw_fn), which sets the new object's
 * speed (+0x4C, the fire mode's +0x1C: 0.35 for the mines, 0.2/0.3 the
 * brick) and its velocity (+0x40..+0x48, the speed along the direction);
 * +0x1C is where it is.
 *
 * With THROWING on By hand (the WEAPONS page; RECOMP_TS2_VR_THROWING=0/1
 * over it), while such a weapon is in hand alone the trigger does not fire
 * it: held, the throw is held; let go, it is thrown -- the fire given for
 * that frame -- and the object made by it moves off at the hand's own
 * velocity as it was let go (the right controller's point in the world,
 * over the last few frames, in units a tick: a unit is a metre, a tick a
 * 60th of a second), times THROW_GAIN (an arm's 8 m/s is about the game's
 * own throw), at most 1.25 times the weapon's own speed. Let go without a
 * throw (the hand under 1.2 m/s) and it goes the game's way, along where
 * the hand points. Remote mines go off with the grip, as before (the
 * second fire). A tick on the hand as it leaves.
 *
 * RECOMP_TS2_VR_THROW_TEST=<m/s> (research, no headset): each throw of the
 * player's made at that speed, forward and 30 degrees up, from the view;
 * every one followed in the log for two seconds. RECOMP_TS2_VR_THROW_GAIN
 * the gain. */
#define TS2_THROW_GAIN      2.5f
#define TS2_THROW_MIN_MPS   1.2f
#define TS2_THROW_MAX_GAME  1.25f
static float g_ts2_vr_throwing = 0.0f;  /* the menu's THROWING: 0 By hand, 1 Trigger */
static int g_ts2_vr_throwing_env = -1;
static const char *const k_ts2_throw_names[2] = { "By hand", "Trigger" };
static struct {
    float    p[8][3], t[8];             /* the right hand in the world, the last frames, and each one's ticks */
    int      n, at;
    int      held;                      /* the trigger held: the throw kept back */
    int      fire;                      /* the throw let go: action 0 given this frame */
    int      pending;                   /* frames left for the velocity below to be given */
    float    v[3];                      /* ... the next thrown object's, units a tick */
    int      in_shot;                   /* the player's thrown weapon in spawn_shot now */
    uint32_t follow;                    /* research: an object followed, */
    int      follow_n;                  /* ... frames left */
} g_ts2_throw;

static int ts2_vr_throwing_by_hand(void)
{
    static int read;
    if (!read) {
        const char *v = getenv("RECOMP_TS2_VR_THROWING");
        read = 1;
        if (v && (*v == '0' || *v == '1'))
            g_ts2_vr_throwing_env = *v - '0';
        if (xbox_vr_enabled() || getenv("RECOMP_VR_MENU_PREVIEW"))
            xbox_vr_page_choice_at(XBOX_VR_PAGE_WEAPONS, "THROWING AND RELOADING", "THROWING", &g_ts2_vr_throwing,
                                   k_ts2_throw_names, 2);
    }
    return (g_ts2_vr_throwing_env >= 0 ? g_ts2_vr_throwing_env : (int)(g_ts2_vr_throwing + 0.5f)) == 0;
}

/* TWO-GUN RELOAD (the WEAPONS page, THROWING AND RELOADING). Per gun (the default): with
 * two guns B (and the flick) reloads the right gun and the left Y the left
 * one (ts2_vr_pad_query). Both on B: B reloads both, as the game does with
 * a pad, and Y does nothing. One gun is the same either way.
 * RECOMP_TS2_VR_RELOAD=0/1 over it. */
static float g_ts2_vr_reload_both = 0.0f;   /* the menu's choice: 0 Per gun, 1 Both on B */
static int g_ts2_vr_reload_env = -1;
static const char *const k_ts2_reload_names[2] = { "Per gun", "Both on B" };

static int ts2_vr_reload_per_gun(void)
{
    static int read;
    if (!read) {
        const char *v = getenv("RECOMP_TS2_VR_RELOAD");
        read = 1;
        if (v && (*v == '0' || *v == '1'))
            g_ts2_vr_reload_env = *v - '0';
        if (xbox_vr_enabled() || getenv("RECOMP_VR_MENU_PREVIEW")) {
            xbox_vr_page_choice_at(XBOX_VR_PAGE_WEAPONS, "THROWING AND RELOADING", "TWO-GUN RELOAD",
                                   &g_ts2_vr_reload_both, k_ts2_reload_names, 2);
            xbox_vr_row_help("TWO-GUN RELOAD",
                             "With a gun in each hand. Per gun: B reloads the right gun and Y the "
                             "left. Both on B: B reloads both, as the game does, and Y does nothing.");
        }
    }
    return (g_ts2_vr_reload_env >= 0 ? g_ts2_vr_reload_env : (int)(g_ts2_vr_reload_both + 0.5f)) == 0;
}

static float ts2_vr_throw_test(void)
{
    static float mps = -1.0f;
    if (mps < 0.0f) {
        const char *v = getenv("RECOMP_TS2_VR_THROW_TEST");
        mps = v && *v ? (float)atof(v) : 0.0f;
    }
    return mps;
}

/* RECOMP_TS2_VR_THROW_TEST=<m/s>,any: every object of the player's shots
 * taken as thrown -- the S47's grenade (its second fire), in a level that
 * has no thrown weapon of its own: Siberia's packs hold no mines, and one
 * given there overflows the stack looking for its model on the disc. */
static int ts2_vr_throw_test_any(void)
{
    static int any = -1;
    if (any < 0) {
        const char *v = getenv("RECOMP_TS2_VR_THROW_TEST");
        any = v && strstr(v, ",any") != NULL;
    }
    return any;
}

static float ts2_vr_throw_gain(void)
{
    static float g = -1.0f;
    if (g < 0.0f) {
        const char *v = getenv("RECOMP_TS2_VR_THROW_GAIN");
        g = v && *v && atof(v) > 0.0 ? (float)atof(v) : TS2_THROW_GAIN;
    }
    return g;
}

/* The weapon in hand 1 when it is thrown (a thrown weapon's record, +8 bit
 * 0x80, its first fire mode making something) and nothing is in hand 0:
 * its number, else -1. */
static int ts2_vr_thrown_weapon(uint32_t player)
{
    int w = player ? ts2_vr_hand_weapon(player, 1) : -1;
    uint32_t rec;

    if (w < 0 || w >= 64 || !k_ts2_vr.weapons || ts2_vr_hand_weapon(player, 0) >= 0)
        return -1;
    rec = k_ts2_vr.weapons + 0x240u * (uint32_t)w;
    if (!ts2_vr_ok(rec, 0x240) || !(TS2_MEM32(rec + 8) & 0x80u) || (int32_t)TS2_MEM32(rec + 0x64) < 0)
        return -1;
    return w;
}

/* A hand's velocity (units a tick) given to weapon w's throw: times the
 * gain, at most TS2_THROW_MAX_GAME of its own speed. */
static void ts2_vr_throw_set(int w, const float hand[3])
{
    float s = 0.0f, most = 0.35f, k = ts2_vr_throw_gain();
    int i;

    if (k_ts2_vr.weapons && w >= 0) {
        float own = TS2_MEMF(k_ts2_vr.weapons + 0x240u * (uint32_t)w + 0x60u + 0x1Cu);
        if (own > 0.01f && own < 5.0f)
            most = own;
    }
    most *= TS2_THROW_MAX_GAME;
    for (i = 0; i < 3; i++) {
        g_ts2_throw.v[i] = hand[i] * k;
        s += g_ts2_throw.v[i] * g_ts2_throw.v[i];
    }
    s = sqrtf(s);
    if (s > most)
        for (i = 0; i < 3; i++)
            g_ts2_throw.v[i] *= most / s;
    g_ts2_throw.pending = 90;           /* a second and a half of frames for the throw to be made */
}

/* Once a frame, from hand 1's update: the hand's place, and the trigger
 * held back and let go for a thrown weapon. */
static void ts2_vr_throw_frame(uint32_t player)
{
    float ticks = k_ts2_vr.ticks ? TS2_MEMF(k_ts2_vr.ticks) : 0.0f, p[3], tr;
    int w = ts2_vr_thrown_weapon(player), now, k;

    g_ts2_throw.fire = 0;
    if (g_ts2_throw.pending > 0 && --g_ts2_throw.pending == 0 && ts2_vr_trace())
        fprintf(stderr, "[TS2-VR] a throw's velocity not given: no thrown object was made\n");
    if (ticks > 0.0f && ticks < 4.0f && ts2_vr_hand_world(player, XBOX_VR_HAND_RIGHT, 0.0f, p)) {
        g_ts2_throw.at = (g_ts2_throw.at + 1) & 7;
        memcpy(g_ts2_throw.p[g_ts2_throw.at], p, sizeof p);
        g_ts2_throw.t[g_ts2_throw.at] = ticks;
        if (g_ts2_throw.n < 8)
            g_ts2_throw.n++;
    }
    if (w < 0 || !ts2_vr_throwing_by_hand() || g_ts2_vr_scene) {
        g_ts2_throw.held = 0;
        return;
    }
    tr = xbox_vr_hand_trigger(XBOX_VR_HAND_RIGHT);
    now = g_ts2_throw.held ? tr > 0.4f : tr > 0.6f;
    if (g_ts2_throw.held && !now) {
        /* Let go: the hand's velocity over the last three frames (about
         * 50 ms: the arm's speed as it opens, not the follow-through). */
        float v[3] = { 0, 0, 0 }, t = 0.0f, mps;
        int a = g_ts2_throw.at, b = (a + 8 - 3) & 7, j;
        if (g_ts2_throw.n >= 4) {
            for (j = 1; j <= 3; j++)
                t += g_ts2_throw.t[(b + j) & 7];
            for (k = 0; k < 3 && t > 0.0f; k++)
                v[k] = (g_ts2_throw.p[a][k] - g_ts2_throw.p[b][k]) / t;
        }
        mps = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]) * 60.0f / TS2_VR_UNITS_PER_METRE;
        if (mps >= TS2_THROW_MIN_MPS) {
            ts2_vr_throw_set(w, v);
            xbox_vr_haptic(XBOX_VR_HAND_RIGHT, 0.4f, 0.04f, 0.0f);
        }
        g_ts2_throw.fire = 1;
        if (ts2_vr_trace() || mps >= TS2_THROW_MIN_MPS)
            fprintf(stderr, "[TS2-VR] %.3f weapon %d %s: the hand at %.1f m/s (%.3f %.3f %.3f a tick)\n",
                    ts2_vr_seconds(), w, mps >= TS2_THROW_MIN_MPS ? "thrown by hand" : "let go (the game's throw)",
                    (double)mps, (double)v[0], (double)v[1], (double)v[2]);
    }
    g_ts2_throw.held = now;
}

/* The object maker (USA sub_00029DA0, k_ts2_vr_throw_fn): a thrown object
 * of the player's, made while a throw is waiting, moves off at the throw's
 * velocity. */
static void ts2_vr_throw_made(void (*make)(void))
{
    uint32_t obj;
    int k;

    make();
    obj = g_eax;
    if (!g_ts2_throw.in_shot || !ts2_vr_ok(obj, 0x50))
        return;
    if (ts2_vr_throw_test() > 0.0f || ts2_vr_trace())
        fprintf(stderr, "[TS2-VR] %.3f thrown object %08X made at %.2f %.2f %.2f, the game's velocity "
                "%.3f %.3f %.3f (speed %.3f)%s\n", ts2_vr_seconds(), obj, ts2_vr_f(obj + 0x1C),
                ts2_vr_f(obj + 0x20), ts2_vr_f(obj + 0x24), ts2_vr_f(obj + 0x40), ts2_vr_f(obj + 0x44),
                ts2_vr_f(obj + 0x48), ts2_vr_f(obj + 0x4C), g_ts2_throw.pending > 0 ? "; the hand's given" : "");
    if (g_ts2_throw.pending > 0) {
        float s = 0.0f;
        for (k = 0; k < 3; k++) {
            TS2_MEMF(obj + 0x40 + 4u * (uint32_t)k) = g_ts2_throw.v[k];
            s += g_ts2_throw.v[k] * g_ts2_throw.v[k];
        }
        TS2_MEMF(obj + 0x4C) = sqrtf(s);
        g_ts2_throw.pending = 0;
    }
    if (ts2_vr_throw_test() > 0.0f || ts2_vr_trace()) {
        g_ts2_throw.follow = obj;
        g_ts2_throw.follow_n = 120;
    }
}

/* Research: the followed object's place every tenth frame. */
static void ts2_vr_throw_follow(void)
{
    uint32_t o = g_ts2_throw.follow;

    if (g_ts2_throw.follow_n <= 0 || !ts2_vr_ok(o, 0x50))
        return;
    if (--g_ts2_throw.follow_n % 10 == 0)
        fprintf(stderr, "[TS2-VR] %.3f   thrown %08X at %.2f %.2f %.2f, velocity %.3f %.3f %.3f\n",
                ts2_vr_seconds(), o, ts2_vr_f(o + 0x1C), ts2_vr_f(o + 0x20), ts2_vr_f(o + 0x24),
                ts2_vr_f(o + 0x40), ts2_vr_f(o + 0x44), ts2_vr_f(o + 0x48));
}

static void ts2_vr_shot(void (*spawn_shot)(void))
{
    uint32_t dir = TS2_MEM32(g_esp + 0x14);
    uint32_t player = ts2_vr_player();
    /* spawn_shot(object, gun, hand or 0, mode, direction, ?, arms, pellet):
     * the shot leaves from the hand record's first three floats (the
     * gun's, without a hand), which fire has just set to the muzzle of the
     * game's own first-person gun -- drawn large, a metre or two ahead of
     * the camera, low and to the right. In VR the gun is in the hand, so
     * every shot ran parallel to the aim from where the game's gun would
     * have been: always off to one side. Moved for the shot to the muzzle
     * of the gun in the hand (the same matrix it is drawn with), for every
     * weapon and pellet, then put back. */
    uint32_t gun = TS2_MEM32(g_esp + 8), hrec = TS2_MEM32(g_esp + 0xC), at = 0;
    float keep[3] = { 0, 0, 0 };
    int moved = 0, k;

    if (player && ts2_vr_live(player) && TS2_MEM32(g_esp + 0x1C) == ts2_vr_arms(player)) {
        uint32_t arms = ts2_vr_arms(player);
        int vr_hand = -1;

        if (hrec == player + TS2P_HAND0 || (!hrec && gun == arms + TS2A_GUN0))
            vr_hand = XBOX_VR_HAND_LEFT;
        else if (hrec == player + TS2P_HAND1 || (!hrec && gun == arms + TS2A_GUN1))
            vr_hand = XBOX_VR_HAND_RIGHT;
        at = hrec ? hrec : gun;
        if (vr_hand >= 0 && ts2_vr_ok(at, 12)) {
            float p[3], q[3], v[3], d2 = 0.0f;
            for (k = 0; k < 3; k++) {
                keep[k] = p[k] = TS2_MEMF(at + 4u * (uint32_t)k);
                d2 += (p[k] - TS2_MEMF(player + TS2P_EYE + 4u * (uint32_t)k)) *
                      (p[k] - TS2_MEMF(player + TS2P_EYE + 4u * (uint32_t)k));
            }
            /* Only a point that is the gun's muzzle: near the eye. */
            if (d2 < 16.0f && ts2_vr_to_hand(player, vr_hand, p, q, v)) {
                int w = ts2_vr_ok(gun, 0x40) ? (int)TS2_MEM32(gun + TS2G_WEAPON) : -1;
                for (k = 0; k < 3; k++)
                    TS2_MEMF(at + 4u * (uint32_t)k) = q[k];
                moved = 1;
                /* Learned from the main hand's shots only (the game's hand
                 * 1): the left gun of a pair is placed mirrored, and its
                 * shots wrote the right gun's muzzle a gun's width to the
                 * side -- the laser jumped across at every alternate shot.
                 * RECOMP_TS2_VR_MUZZLE_ANY_HAND=1 learns from both. */
                if (w >= 0 && w < 64 && (vr_hand == XBOX_VR_HAND_RIGHT || ts2_muzzle_any_hand())) {
                    memcpy(g_ts2_vr_muzzle[w], v, sizeof v);
                    g_ts2_vr_muzzle_set[w] = 1;
                    g_ts2_vr_muzzle_key[w] = ts2_weapon_key(w);
                    ts2_muzzle_keep(w, v);
                }
                if (ts2_vr_trace())
                    fprintf(stderr, "[TS2-VR] shot start moved to the hand's muzzle: view %.3f %.3f %.3f\n",
                            (double)v[0], (double)v[1], (double)v[2]);
            }
        }
    }

    if (ts2_vr_trace() && player && ts2_vr_ok(dir, 12) &&
        TS2_MEM32(g_esp + 0x1C) == ts2_vr_arms(player)) {
        fprintf(stderr, "[TS2-VR] %.3f shot dir %.3f %.3f %.3f  view %.3f %.3f %.3f\n",
                ts2_vr_seconds(), ts2_vr_f(dir), ts2_vr_f(dir + 4), ts2_vr_f(dir + 8),
                ts2_vr_f(player + TS2P_FORWARD), ts2_vr_f(player + TS2P_FORWARD + 4),
                ts2_vr_f(player + TS2P_FORWARD + 8));
        uint32_t from = at ? at : (hrec ? hrec : gun);
        fprintf(stderr, "[TS2-VR]   from %08X at %.3f %.3f %.3f (gun %08X, hand %08X, hand 1 is %08X)\n",
                from, ts2_vr_ok(from, 12) ? ts2_vr_f(from) : 0.0f,
                ts2_vr_ok(from, 12) ? ts2_vr_f(from + 4) : 0.0f,
                ts2_vr_ok(from, 12) ? ts2_vr_f(from + 8) : 0.0f, gun, hrec, player + TS2P_HAND1);
    }
    {
        /* A thrown weapon of the player's (ts2_vr_throw_made gives the
         * object it makes the hand's velocity); RECOMP_TS2_VR_THROW_TEST
         * makes one here, from the view. */
        int w = ts2_vr_ok(gun, 0x40) ? (int)TS2_MEM32(gun + TS2G_WEAPON) : -1;
        uint32_t rec = w >= 0 && w < 64 && k_ts2_vr.weapons ? k_ts2_vr.weapons + 0x240u * (uint32_t)w : 0;
        g_ts2_throw.in_shot = player && TS2_MEM32(g_esp + 0x1C) == ts2_vr_arms(player) && ts2_vr_ok(rec, 0x240) &&
                              (((TS2_MEM32(rec + 8) & 0x80u) && (int32_t)TS2_MEM32(rec + 0x64) >= 0) ||
                               ts2_vr_throw_test_any());
        if (g_ts2_throw.in_shot && ts2_vr_throw_test() > 0.0f && !xbox_vr_active()) {
            float v[3], s = ts2_vr_throw_test() * TS2_VR_UNITS_PER_METRE / 60.0f;
            for (k = 0; k < 3; k++)
                v[k] = (0.866f * ts2_vr_f(player + TS2P_FORWARD + 4u * (uint32_t)k) +
                        0.5f * ts2_vr_f(player + 0x124 + 4u * (uint32_t)k)) * s;
            ts2_vr_throw_set(w, v);
            fprintf(stderr, "[TS2-VR] %.3f throw test: weapon %d thrown at %.1f m/s (%.3f %.3f %.3f a tick, "
                    "given %.3f %.3f %.3f)\n", ts2_vr_seconds(), w, (double)ts2_vr_throw_test(), (double)v[0],
                    (double)v[1], (double)v[2], (double)g_ts2_throw.v[0], (double)g_ts2_throw.v[1],
                    (double)g_ts2_throw.v[2]);
        }
    }
    if (!g_ts2_throw.in_shot) {
        /* A flash of light where the shot starts (the first pellet only),
         * the hand's muzzle for the player's own guns -- not for a throw. */
        uint32_t from = TS2_MEM32(g_esp + 0xC) ? TS2_MEM32(g_esp + 0xC) : TS2_MEM32(g_esp + 8);
        if (ts2_vr_trace())
            fprintf(stderr, "[TS2-VR] shot: pellet %u, own lights %d, from %08X, swap %lu\n",
                    TS2_MEM32(g_esp + 0x20), ts2_vr_own(), from, hle_d3d8_shadow_swaps());
        if (TS2_MEM32(g_esp + 0x20) == 0 && ts2_vr_own() && ts2_vr_ok(from, 12)) {
            float p[3];
            int wpn = ts2_vr_ok(gun, 0x40) ? (int)TS2_MEM32(gun + TS2G_WEAPON) : -1;
            for (k = 0; k < 3; k++)
                p[k] = TS2_MEMF(from + 4u * (uint32_t)k);
            /* Every weapon for now: which have no flash of their own (a
             * silenced one?) is not in anything found yet -- hand record
             * +0x98 is 1 after a Luger's shot and 0 after the sniper
             * rifle's, which does draw a flash (PC). */
            (void)wpn;
            if (p[0] == p[0] && fabsf(p[0]) < 1.0e5f && fabsf(p[1]) < 1.0e5f && fabsf(p[2]) < 1.0e5f)
                ts2_vr_flash_add(p);
        }
    }
    spawn_shot();
    g_ts2_throw.in_shot = 0;
    if (moved)
        for (k = 0; k < 3; k++)
            TS2_MEMF(at + 4u * (uint32_t)k) = keep[k];
}

/* ---- 5. Weapons ----
 *
 * A weapon slot (0..k_ts2_vr.slot_count-1) is what the player selects; its
 * loadout (k_ts2_vr.loadouts, 0x24 bytes each) names the weapon in each
 * hand (+8 hand 0, +0xC hand 1, -1 none). arms+0x984 + 4 * slot says the
 * slot is owned. Y asks for the next owned slot, in the order of the
 * game's cycle table, by writing arms+0xC8; the hands then lower the held
 * weapon and raise the new one, and arms+0xCC follows. Writing arms+0xC8
 * with an owned slot does the same switch, animation and all.
 *
 * RECOMP_TS2_VR_SELECT=<s>:<slot>[,<s>:<slot>...]  test: ask for <slot>
 *                              <s> seconds after the level starts */
static void ts2_vr_list_weapons(uint32_t arms)
{
    uint32_t slot;

    fprintf(stderr, "[TS2-VR] weapons: slot held %u wanted %u\n",
            TS2_MEM32(arms + TS2A_SLOT_HELD), TS2_MEM32(arms + TS2A_SLOT_WANT));
    for (slot = 0; slot < k_ts2_vr.slot_count; slot++) {
        int w0 = (int)TS2_MEM32(k_ts2_vr.loadouts + slot * 0x24u + 8);
        int w1 = (int)TS2_MEM32(k_ts2_vr.loadouts + slot * 0x24u + 12);

        if (!TS2_MEM32(arms + TS2A_OWNED + 4 * slot))
            continue;
        fprintf(stderr, "[TS2-VR]   slot %2u owned (%s): weapon %d in hand 0, %d in hand 1\n",
                slot, ts2_vr_slot_name(slot), w0, w1);
    }
}

static int ts2_vr_select_weapon(uint32_t arms, uint32_t slot)
{
    /* Slot 0 is Unarmed: always there to switch to. */
    if (slot >= k_ts2_vr.slot_count || (slot && !TS2_MEM32(arms + TS2A_OWNED + 4 * slot)))
        return 0;
    if (TS2_MEM32(arms + TS2A_SLOT_WANT) != TS2_MEM32(arms + TS2A_SLOT_HELD))
        return 0;               /* a switch is still running */
    TS2_MEM32(arms + TS2A_SLOT_WANT) = slot;
    return 1;
}

/* Which wedge of the VR weapon wheel a slot goes in, by the name the game
 * gives it (TimeSplitters 2 names its guns plainly). */
static int ts2_vr_kind(const char *name)
{
    char n[64];
    int i;

    for (i = 0; i < 63 && name[i]; i++)
        n[i] = (name[i] >= 'A' && name[i] <= 'Z') ? (char)(name[i] + 32) : name[i];
    n[i] = 0;
    if (strstr(n, "launcher") || strstr(n, "rocket") || strstr(n, "minigun") ||
        strstr(n, "flame") || strstr(n, "plasma") || strstr(n, "electro") || strstr(n, "cannon"))
        return XBOX_VR_WHEEL_HEAVY;
    if (strstr(n, "mine") || strstr(n, "remote") || strstr(n, "uplink") ||
        strstr(n, "sensor") || strstr(n, "camera") || strstr(n, "detonat"))
        return XBOX_VR_WHEEL_GADGETS;
    if (strstr(n, "grenade") || strstr(n, "brick") || strstr(n, "molotov") ||
        strstr(n, "bomb") || strstr(n, "throw") || strstr(n, "knife"))
        return XBOX_VR_WHEEL_THROWN;
    if (strstr(n, "pistol") || strstr(n, "luger") || strstr(n, "revolver") ||
        strstr(n, "colt") || strstr(n, "magnum") || strstr(n, "derringer") ||
        strstr(n, "handgun") || strstr(n, "flare"))
        return XBOX_VR_WHEEL_PISTOLS;
    return XBOX_VR_WHEEL_RIFLES;
}

/* Once a frame in VR: the wheel lists what the player owns, and a choice
 * made on it is asked for the way the game's own next-weapon button asks
 * (arms+0xC8, the animated switch). */
static void ts2_vr_wheel(uint32_t arms)
{
    XboxVrWheelItem items[XBOX_VR_WHEEL_MAX];
    int n = 0, choice;
    uint32_t slot;

    /* Unarmed (slot 0, the fists) is always on the list, and pinned to the
     * bottom of the hand wheel: putting the gun away is always the same
     * reach. The game names it as it names the others. */
    {
        const char *name = ts2_vr_slot_name(0);
        items[n].id = 0;
        items[n].kind = XBOX_VR_WHEEL_GADGETS;
        items[n].ammo = -1;
        snprintf(items[n].name, sizeof items[n].name, "%s", name[0] && strcmp(name, "-") ? name : "Unarmed");
        n++;
        xbox_vr_wheel_set_pinned(0);
    }
    for (slot = 1; slot < k_ts2_vr.slot_count && n < XBOX_VR_WHEEL_MAX; slot++) {
        const char *name;

        if (!TS2_MEM32(arms + TS2A_OWNED + 4 * slot))
            continue;
        name = ts2_vr_slot_name(slot);
        if (!name[0] || !strcmp(name, "-"))
            continue;
        items[n].id = (int)slot;
        items[n].kind = ts2_vr_kind(name);
        items[n].ammo = -1;
        snprintf(items[n].name, sizeof items[n].name, "%s", name);
        n++;
    }
    xbox_vr_wheel_set_items(items, n, (int)TS2_MEM32(arms + TS2A_SLOT_HELD));
    if ((choice = xbox_vr_wheel_take_choice()) >= 0 &&
        !ts2_vr_select_weapon(arms, (uint32_t)choice))
        fprintf(stderr, "[TS2-VR] the wheel's choice (slot %d) was refused\n", choice);
}

static void ts2_vr_select_test(uint32_t arms, double level_t)
{
    static char spec[256];
    static int  parsed = -1, done[16], n;
    static double at[16];
    static uint32_t slot[16];
    int i;

    if (parsed < 0) {
        const char *v = getenv("RECOMP_TS2_VR_SELECT");
        char *p, *tok;

        parsed = 0;
        if (v && *v) {
            strncpy(spec, v, sizeof spec - 1);
            for (tok = strtok(spec, ","); tok && n < 16; tok = strtok(NULL, ","))
                if ((p = strchr(tok, ':')) != NULL) {
                    at[n] = atof(tok);
                    slot[n++] = (uint32_t)strtoul(p + 1, NULL, 0);
                }
            parsed = n > 0;
        }
    }
    for (i = 0; parsed && i < n; i++)
        if (!done[i] && level_t >= at[i]) {
            done[i] = 1;
            fprintf(stderr, "[TS2-VR] %.3f select slot %u: %s\n", ts2_vr_seconds(), slot[i],
                    ts2_vr_select_weapon(arms, slot[i]) ? "asked" : "refused");
        }
}

/* RECOMP_TS2_VR_GIVE=<slot>[,<slot>...]: test only -- mark weapon slots
 * owned when a level starts (arms+0x984 + 4 * slot), to have something to
 * switch to. The guns come with whatever ammo the game gives them. */
static void ts2_vr_give_test(uint32_t arms)
{
    const char *v = getenv("RECOMP_TS2_VR_GIVE");
    char *end;

    while (v && *v) {
        unsigned long slot = strtoul(v, &end, 0);

        if (end == v)
            break;
        if (slot < k_ts2_vr.slot_count)
            TS2_MEM32(arms + TS2A_OWNED + 4 * slot) = 1;
        v = *end == ',' ? end + 1 : end;
    }
    /* RECOMP_TS2_VR_AMMO=<n> (test): every ammo type's reserve
     * (arms+0xA2C + 4 x type) set to n. */
    v = getenv("RECOMP_TS2_VR_AMMO");
    if (v && *v) {
        uint32_t t, n = (uint32_t)strtoul(v, NULL, 0);
        for (t = 0; t < 28; t++)
            TS2_MEM32(arms + 0xA2C + 4 * t) = n;
    }
}

/* RECOMP_TS2_VR_STRINGS=<file>: write the game's strings in the language
 * in use, id and text, once, when a level starts. */
static void ts2_vr_strings_dump(void)
{
    static int done;
    const char *v = getenv("RECOMP_TS2_VR_STRINGS");
    FILE *f;
    uint32_t id;

    if (done || !v || !*v || !(f = fopen(v, "w")))
        return;
    done = 1;
    for (id = 0; id < 4000; id++) {
        const char *t = ts2_vr_text(id), *c;

        if (!*t)
            continue;
        fprintf(f, "%u\t", id);
        for (c = t; *c && c - t < 200; c++)
            fputc(*c == '\n' ? '|' : *c, f);
        fputc('\n', f);
    }
    fclose(f);
}

/* RECOMP_TS2_VR_SNAP=<prefix> with RECOMP_TS2_VR_SNAP_AT=<s>[,<s>...]:
 * research only -- write the game's .data and .bss (k_ts2_vr.data) to
 * <prefix><n>.bin <s> seconds after the level starts, for diffing states
 * (paused or not, and so on). */
static void ts2_vr_snap_test(double level_t)
{
    static int n, done[8], count = -1;
    static double at[8];
    const char *prefix = getenv("RECOMP_TS2_VR_SNAP");
    int i;

    if (count < 0) {
        const char *v = getenv("RECOMP_TS2_VR_SNAP_AT");
        char *end;

        count = 0;
        while (prefix && v && *v && count < 8) {
            at[count] = strtod(v, &end);
            if (end == v)
                break;
            count++;
            v = *end == ',' ? end + 1 : end;
        }
    }
    for (i = 0; i < count; i++)
        if (!done[i] && level_t >= at[i]) {
            char path[512];
            FILE *f;

            done[i] = 1;
            snprintf(path, sizeof path, "%s%d.bin", prefix, n++);
            if (k_ts2_vr.data && (f = fopen(path, "wb")) != NULL) {
                fwrite((const uint8_t *)((uintptr_t)k_ts2_vr.data + g_xbox_mem_offset), 1,
                       k_ts2_vr.data_size, f);
                fclose(f);
                fprintf(stderr, "[TS2-VR] %.3f snapshot %s\n", ts2_vr_seconds(), path);
            }
        }
}

/* ---- 6. The first-person weapon ----
 *
 * view_model (sub_000AF8A0 in USA) draws the first-person weapon of the
 * player being drawn ([k_ts2_vr.current]), after the world and before the
 * HUD: it narrows the viewport's depth range so the weapon is in front of
 * everything, draws the objects in that player's own list (room 0xC9 +
 * player+4; the level's rooms are 0..0xC8) through draw_room
 * (sub_0014E6F0) in layers 0, 2 and 1, then, for each hand, a sprite that
 * only one weapon (id 15) has (sub_000AF440). draw_room draws each object
 * with one call of draw_instance (sub_0012A5F0, first argument the
 * object's +0x3C, its model instance).
 *
 * The list holds one object per hand that holds a gun: the hand's own
 * object (hand+0x44), which is the arm, the hand and the gun in one model.
 * The gun's object (gun+0xA4) is not in the list and is not drawn here. So
 * the two guns of a pair are two calls of draw_instance, told apart by the
 * instance: hand n's is hand n's object's +0x3C. Checked with
 * RECOMP_TS2_VR_GUN_TEST below on dual Lugers in an Arcade match: hide
 * took both guns and arms away and nothing else, hide0 the left-hand
 * one, hide1 the right-hand one, hideother nothing.
 *
 * In VR the view model's draws are tagged for the renderer, which moves
 * them onto the controllers (xbox_vr.h): hand 1, the main gun, GUN_RIGHT;
 * hand 0, the second gun of a pair, GUN_LEFT; anything else in the list
 * (nothing was seen) GUN_RIGHT. Player 1 only. The game places each
 * hand's model at a point given by its weapon (weapon table +0x38,
 * +0x3C, +0x40: x right, y up, z, in the camera's space, -z ahead; the
 * Luger 0.15, -0.21, -0.39, the Minigun 0.15, -0.59, -0.39), mirrored in
 * x for hand 0, and moves it from there only to animate (raising,
 * recoil). That point is each hand's anchor: what goes to the controller.
 *
 * RECOMP_TS2_VR_GUN_TEST (research, works without VR too):
 *   trace    log the view model's draws every two seconds: each instance,
 *            its hand, the tag it was drawn with, and the model-view
 *            (c64-c67) it left, against the weapon's own point
 *   hide     skip the view model entirely
 *   hide0 / hide1  skip hand 0's / hand 1's instance
 *   hideother      skip the instances of neither hand
 */
#define TS2H_OBJECT     0x44u     /* hand: its first-person object (arm, hand, gun) */
#define TS2G_OBJECT     0xA4u     /* gun slot: the gun's own object (not in the view list) */
#define TS2O_INSTANCE   0x3Cu     /* object: its model instance */
#define TS2W_SIZE       0x240u
#define TS2W_VIEW_POS   0x38u     /* weapon: where the first-person model sits (3 floats) */

/* The renderer's copy of the vertex constants as the title set them
 * (xboxrecomp hle_d3d8_record.c): research only, for the trace. */
extern const float *hle_d3d8_interp_constants(void);
/* And what the renderer knows of the draw in hand (xboxrecomp d3d8_vsh.c,
 * d3d8_device.c): research only, for the trace. */
extern int            d3d8_vsh_bound_uses_projection(void);
extern uint32_t       d3d8_vsh_bound_reads(int first, int count);
extern void           d3d8_vsh_get_screenspace(float scale[4], float offset[4], int *enabled);
extern void           xbox_D3D8DeviceSync(const char *why);   /* d3d8_xbox.h: the device thread */
extern const uint32_t *d3d8_GetRenderStates(void);

/* The renderer's state for the draw in hand, one line: does the program go
 * through a projection, which constant groups it reads (bit g = c[4g..4g+3],
 * c0-c95), the depth mode (ZENABLE 1 Z, 2 W-buffer) and write, and the
 * screen-space transform the program ends in (undone to clip space). */
static void ts2_vr_trace_draw_state(const char *what)
{
    float sc[4] = { 0 }, of[4] = { 0 };
    int en = 0;
    const uint32_t *rs;

    /* The renderer's state as the draw in hand will find it: with the
     * device thread on, once it has run the draws before. */
    xbox_D3D8DeviceSync("a TS2 draw traced");
    rs = d3d8_GetRenderStates();
    d3d8_vsh_get_screenspace(sc, of, &en);
    fprintf(stderr, "[TS2-VR]     %s: projection %d, reads c0-c95 groups %06X, zenable %u zwrite %u, "
            "screenspace %d scale %.3f %.3f %.6g %.3f offset %.3f %.3f %.6g %.3f\n", what,
            d3d8_vsh_bound_uses_projection(), d3d8_vsh_bound_reads(0, 96),
            rs ? rs[7] : 0u, rs ? rs[14] : 0u, en, (double)sc[0], (double)sc[1], (double)sc[2],
            (double)sc[3], (double)of[0], (double)of[1], (double)of[2], (double)of[3]);
}

enum { TS2_GUN_OFF = 0, TS2_GUN_TRACE, TS2_GUN_HIDE, TS2_GUN_HIDE0, TS2_GUN_HIDE1,
       TS2_GUN_HIDE_OTHER };

static uint32_t g_ts2_vr_vm_player;   /* set while view_model draws this player's */
static int      g_ts2_vr_vm_log;      /* this pass is logged (trace) */

static int ts2_vr_gun_test(void)
{
    static int t = -1;

    if (t < 0) {
        const char *v = getenv("RECOMP_TS2_VR_GUN_TEST");

        t = TS2_GUN_OFF;
        if (k_ts2_vr.players && v && *v) {
            t = !strcmp(v, "hide") ? TS2_GUN_HIDE : !strcmp(v, "hide0") ? TS2_GUN_HIDE0 :
                !strcmp(v, "hide1") ? TS2_GUN_HIDE1 :
                !strcmp(v, "hideother") ? TS2_GUN_HIDE_OTHER : TS2_GUN_TRACE;
            fprintf(stderr, "[TS2-VR] first-person weapon test: %s\n", v);
        }
    }
    return t;
}

static uint32_t ts2_vr_hand_record(uint32_t player, int h)
{
    return player + (h ? TS2P_HAND1 : TS2P_HAND0);
}

/* The weapon in hand h, or -1. */
static int ts2_vr_hand_weapon(uint32_t player, int h)
{
    uint32_t arms = ts2_vr_arms(player);
    int w = arms ? (int)TS2_MEM32(arms + (h ? TS2A_GUN1 : TS2A_GUN0) + TS2G_WEAPON) : -1;

    return w >= 0 && w < 64 ? w : -1;
}

/* ---- 4b. A pair of guns, each on its own trigger ----
 *
 * The game has no trigger per hand. Each frame player_weapons (sub_000B72F0
 * in USA) runs hand_update (sub_000B6450, arguments: the hand record, its
 * number) for hand 1 and then hand 0. Both read the same fire actions --
 * action 0 (player+0x18, right trigger) and action 1 (+0x1C, left trigger,
 * which fires the pistols too) -- through two pad queries, held
 * (sub_000DA2D0) and newly pressed (sub_000DA280), each taking the pad and
 * returning a game button mask. And a hand only fires on its turn: from
 * 0x000B6B24, with hand 0 holding a gun (player+0x208, hand 0's +0x34, is
 * 1), the turn passes to hand 0 when its timer is ahead, or hand 1 is not
 * holding (player+0x55C, hand 1's +0x34, is not 1), or hand 1 cannot fire;
 * hand_update fires only when the turn is its own number (0x000B6C9A and
 * three more). So with two guns every press fired the next one in turn,
 * whichever trigger it was.
 *
 * In VR, while hand_update runs for a hand of player 1 holding two guns:
 * the pad queries for that player's pad answer the fire actions from that
 * hand's controller trigger only (right: hand 1, the main gun; left: hand
 * 0), as action 0; and the other hand's +0x34 reads 0 if it was 1, which is
 * the only thing the turn rule reads of it, so the turn is always this
 * hand's. Put back as soon as hand_update returns (unless the game changed
 * it meanwhile). A single gun is left alone: both triggers as before. */
static int      g_ts2_vr_gun_hand = -1;     /* the hand whose hand_update is running, -2 with one gun, or -1 */
static uint32_t g_ts2_vr_gun_pad;           /* its player's pad */
static uint32_t g_ts2_vr_gun_fire, g_ts2_vr_gun_alt;   /* actions 0 and 1's masks */
static int      g_ts2_vr_trig_held[2], g_ts2_vr_trig_new[2];
static int      g_ts2_vr_grip_held[2], g_ts2_vr_grip_new[2];  /* each hand's grip: its gun's second fire */
static uint32_t g_ts2_vr_gun_reload;        /* action 3's mask (reload) */
static int      g_ts2_vr_rel_held, g_ts2_vr_rel_new;   /* the left Y: hand 0's reload */

static int ts2_vr_hand_weapon(uint32_t player, int h);

/* GUN SWAY off (the VR menu's GUN page, the default): hand_update places the
 * hand's first-person model each frame (its object, hand+0x44: +0x58/+0x5C/
 * +0x60 the weapon's own point, table +0x38, plus the walk's bob at
 * player+0x1C8/+0x1CC/+0x1D0; +0x70/+0x74 the weapon's pitch and yaw plus a
 * tilt after the crosshair, player+0x898/+0x894; +0x7C its roll, table
 * +0x4C less [k_ts2_vr_sway[0]], plus a lean). In VR the gun is on the hand,
 * and all of that moved it about the hand. The bob and the crosshair read
 * as 0 while the hand's update runs (and are put back after), and the roll
 * is set without the lean. Raising, lowering and recoil are kept. */
static void (*g_ts2_vr_hu_fn)(void);

static void ts2_vr_hand_update_still(void)
{
    static const uint32_t at[5] = { 0x1C8, 0x1CC, 0x1D0, 0x894, 0x898 };
    uint32_t player = ts2_vr_player(), hand = TS2_MEM32(g_esp + 4), obj;
    int idx = (int)TS2_MEM32(g_esp + 8), still = player && xbox_vr_active() && !xbox_vr_gun_sway();
    int w, k;
    float keep[5];

    if (still)
        for (k = 0; k < 5; k++) {
            keep[k] = TS2_MEMF(player + at[k]);
            TS2_MEMF(player + at[k]) = 0.0f;
        }
    g_ts2_vr_hu_fn();
    if (!still)
        return;
    for (k = 0; k < 5; k++)
        TS2_MEMF(player + at[k]) = keep[k];
    obj = TS2_MEM32(hand + 0x44);
    w = ts2_vr_hand_weapon(player, idx);
    if (w >= 0 && k_ts2_vr_sway[0] && k_ts2_vr.weapons && ts2_vr_ok(obj, 0x80))
        TS2_MEMF(obj + 0x7C) = ts2_vr_f(k_ts2_vr.weapons + TS2W_SIZE * (uint32_t)w + 0x4C) -
                               TS2_MEMF(k_ts2_vr_sway[0]);
}

static void ts2_vr_hand_update(void (*hand_update)(void))
{
    uint32_t hand = TS2_MEM32(g_esp + 4), other, saved;
    int idx = (int)TS2_MEM32(g_esp + 8), was, now;
    uint32_t player = ts2_vr_player();
    float t;

    if (idx == 1 && player && hand == player + TS2P_HAND1 && !xbox_vr_active() && ts2_vr_melee_test())
        ts2_vr_gun_melee(player);       /* research, without a headset */
    /* Not while the pause menu is up over a running game (a network
     * game's, g_ts2_pause_menu): no swing hits and no throw while the
     * hands are on its controls. */
    if (!player || !ts2_vr_live(player) || g_ts2_pause_menu > 0 || (idx != 0 && idx != 1) ||
        hand != player + (idx ? TS2P_HAND1 : TS2P_HAND0)) {
        hand_update();
        return;
    }
    g_ts2_vr_hu_fn = hand_update;
    hand_update = ts2_vr_hand_update_still;
    if (idx == 1) {
        ts2_vr_gun_melee(player);       /* a gun swung as a punch: its hit */
        ts2_vr_throw_frame(player);     /* a thrown weapon held back and let go */
    }
    if (ts2_vr_hand_weapon(player, 0) < 0 || ts2_vr_hand_weapon(player, 1) < 0) {
        /* One gun, in the right hand: it fires from the right trigger and its
         * second fire (action 1) from the right grip; the left hand only
         * steadies it: with one gun, only the right trigger and grip do
         * anything. The left trigger presses action 1's button too; while
         * this hand's update runs, action 1 reads as pressed only with the
         * right grip (-2 below, ts2_vr_pad_query). */
        g_ts2_vr_trig_held[idx] = g_ts2_vr_trig_new[idx] = 0;
        g_ts2_vr_rel_held = g_ts2_vr_rel_new = 0;
        g_ts2_vr_gun_hand = -2;
        g_ts2_vr_gun_pad = TS2_MEM32(player);
        g_ts2_vr_gun_fire = TS2_MEM32(player + 0x18);
        g_ts2_vr_gun_alt = TS2_MEM32(player + 0x1C);
        hand_update();
        g_ts2_vr_gun_hand = -1;
        return;
    }
    /* The trigger, with a little hysteresis: on at 0.6, off at 0.4. */
    t = xbox_vr_hand_trigger(idx ? XBOX_VR_HAND_RIGHT : XBOX_VR_HAND_LEFT);
    was = g_ts2_vr_trig_held[idx];
    now = was ? t > 0.4f : t > 0.6f;
    g_ts2_vr_trig_new[idx] = now && !was;
    g_ts2_vr_trig_held[idx] = now;
    {
        /* And its grip, its own gun's second fire, as the right grip is with
         * one gun (with two guns the left hand does what the right does,
         * for the left gun -- the left S47's grenades from the left grip;
         * the ammo is the pair's). hand_update asks action 1 for the hand
         * whose turn it is, as it does action 0. */
        int g = xbox_vr_control_down(idx ? "vr_bind_rgrip" : "vr_bind_lgrip");
        g_ts2_vr_grip_new[idx] = g && !g_ts2_vr_grip_held[idx];
        g_ts2_vr_grip_held[idx] = g;
    }
    if (idx == 0) {
        /* And the left Y, the left gun's reload. hand_update decides each
         * hand's reload itself, from the held query of action 3
         * (0x000B6BF6, and 0x000B699A), so hand 0's answer is Y's and
         * nothing else's: B and the flick, which press the pad's reload,
         * reload the right gun only. Unless TWO-GUN RELOAD is on Both on B
         * (ts2_vr_pad_query). Y presses no pad button in TS2
         * (xbox_vr_title_bind, where the profile's bindings are followed). */
        int y = xbox_vr_control_down("vr_bind_y");
        g_ts2_vr_rel_new = y && !g_ts2_vr_rel_held;
        g_ts2_vr_rel_held = y;
    }

    other = player + (idx ? TS2P_HAND0 : TS2P_HAND1);
    saved = TS2_MEM32(other + 0x34);
    if (saved == 1)
        TS2_MEM32(other + 0x34) = 0;
    g_ts2_vr_gun_hand = idx;
    g_ts2_vr_gun_pad = TS2_MEM32(player);
    g_ts2_vr_gun_fire = TS2_MEM32(player + 0x18);
    g_ts2_vr_gun_alt = TS2_MEM32(player + 0x1C);
    g_ts2_vr_gun_reload = TS2_MEM32(player + 0x24);
    hand_update();
    g_ts2_vr_gun_hand = -1;
    if (saved == 1 && TS2_MEM32(other + 0x34) == 0)
        TS2_MEM32(other + 0x34) = saved;
}

/* ── VR: crouching by crouching ─────────────────────────────────────────
 *
 * Crouch by physically crouching. The game has a crouch of
 * its own (action 5, the left stick click), decided once a frame in the
 * player's update (USA sub_001463D0, 0x0014677D-0x0014681B): in the
 * profile's toggle mode ([player+0x14]+2 bit 4) a press flips it, from the
 * pad query that returns to 0x001467CC, else it is held, from the one that
 * returns to 0x001467ED; crouched is player+0xC bit 0. It does not ask when
 * dead (state 4), on a ladder or a turret, in a phone call (state 9), and
 * clears it there. Crouched, the eye's
 * target height drops from +0xC8 to +0xCC (less the model's +0xD4), and the
 * eye (+0xD8) moves there at the game's own rate; the walk is slower.
 * Here the head, low by the COMFORT page's CROUCH DEPTH (xbox_vr_head_crouched),
 * answers those two queries as the button would: held while low, or one
 * press when low or high comes to differ from the game's crouch (and again
 * when the head is still low after the game stopped asking -- a ladder, a
 * call, a respawn -- as holding does). Player 1, a live level. The profile's
 * setting is never written. The stick click still crouches on its own
 * (seated play). And as the head's own height already shows a crouch it
 * made, the eye the game lowers for one the head started is put back in
 * the drawn view (ts2_vr_crouch_lift, xbox_vr_set_camera_lift): the view
 * goes down with the head, once. A crouch the stick made first is left as
 * it is (taking it over would pop the view up).
 * RECOMP_TS2_VR_CROUCH_TEST=1 (research): a fake head, low 3 s and up 3 s,
 * without a headset; logs each change. */
static int g_ts2_vr_crouch_last = -1;   /* the toggle query's last answered head (low or not) */
static unsigned g_ts2_vr_crouch_asked;  /* the present the toggle query was last answered at */
static int g_ts2_vr_crouch_started;     /* this update's crouch was the head's press */
static int g_ts2_vr_crouch_owned;       /* the game's crouch is the head's: its eye drop put back */

static int ts2_vr_crouch_test(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("RECOMP_TS2_VR_CROUCH_TEST");
        on = v && *v && strcmp(v, "0") != 0;
    }
    return on;
}

static int ts2_vr_crouch_low(void)
{
    if (ts2_vr_crouch_test())
        return ((int)(ts2_vr_seconds() / 3.0)) & 1;
    return xbox_vr_active() && xbox_vr_head_crouched();
}

static void ts2_vr_crouch_query(uint32_t pad, int toggle)
{
    uint32_t player = ts2_vr_player(), mask, crouched;
    int low;

    if (!player || pad != TS2_MEM32(player) || !ts2_vr_ok(player, 0x104) ||
        !(ts2_vr_live(player) || (ts2_vr_crouch_test() && ts2_vr_playing())))
        return;
    mask = TS2_MEM32(player + 0x18 + 4 * 5);    /* action 5, crouch */
    if (!mask) {
        static int said;
        if (!said++)
            fprintf(stderr, "[TS2-VR] crouch by head: the profile has crouch on no button\n");
        return;
    }
    low = ts2_vr_crouch_low();
    crouched = TS2_MEM32(player + 0xC) & 1u;
    if (!toggle) {
        if (low) {
            g_eax |= mask;
            if (!crouched)
                g_ts2_vr_crouch_started = 1;
        }
    } else {
        int skipped = g_ts2_vr_crouch_asked + 3u < g_ts2_hud_frame;
        if ((low != g_ts2_vr_crouch_last && (int)crouched != low) || (skipped && low && !crouched)) {
            g_eax |= mask;                      /* one press: the game flips it */
            if (low)
                g_ts2_vr_crouch_started = 1;
        }
        g_ts2_vr_crouch_last = low;
        g_ts2_vr_crouch_asked = g_ts2_hud_frame;
    }
    if (ts2_vr_crouch_test()) {
        static int was = -1;
        if (low != was) {
            was = low;
            fprintf(stderr, "[TS2-VR] %.3f crouch test: head %s, %s query, crouched %u, eye %.3f (target %.3f, "
                    "standing %.3f, crouched %.3f, model %.3f)\n", ts2_vr_seconds(), low ? "low" : "up",
                    toggle ? "toggle" : "hold", crouched, (double)TS2_MEMF(player + 0xD8),
                    (double)TS2_MEMF(player + 0xDC), (double)TS2_MEMF(player + 0xC8),
                    (double)TS2_MEMF(player + 0xCC), (double)TS2_MEMF(player + 0xD4));
        }
    }
}

/* After the camera is built: while the game's crouch is the head's, how
 * far its eye is below standing ((+0xC8 - +0xD4) - +0xD8, following the
 * game's own easing), for the drawn view to put back. Kept until the eye is
 * back up, so standing up (or a ladder clearing the crouch) does not jump. */
static void ts2_vr_crouch_lift(void)
{
    uint32_t player = ts2_vr_player(), cam;
    uint32_t crouched;
    float stand, lift;
    int low;

    if (!(xbox_vr_active() || ts2_vr_crouch_test()) || !player || !k_ts2_vr.camera)
        return;
    cam = TS2_MEM32(k_ts2_vr.camera);
    if (!cam || cam != TS2_MEM32(player + 8) || !ts2_vr_ok(player, 0x104) ||
        !(ts2_vr_live(player) || (ts2_vr_crouch_test() && ts2_vr_playing())))
        return;
    crouched = TS2_MEM32(player + 0xC) & 1u;
    low = ts2_vr_crouch_low();
    if (g_ts2_vr_crouch_started) {
        if (crouched && low)
            g_ts2_vr_crouch_owned = 1;          /* the head's press made it */
        g_ts2_vr_crouch_started = 0;
    }
    stand = TS2_MEMF(player + 0xC8) - TS2_MEMF(player + 0xD4);
    lift = g_ts2_vr_crouch_owned ? stand - TS2_MEMF(player + 0xD8) : 0.0f;
    if (!(lift > 0.0f) || lift > 2.0f)
        lift = 0.0f;
    if (g_ts2_vr_crouch_owned && !crouched && lift < 0.002f)
        g_ts2_vr_crouch_owned = 0;
    xbox_vr_set_camera_lift(lift);
    if (ts2_vr_crouch_test()) {
        static float was = -1.0f;
        if (fabsf(lift - was) > 0.05f || (lift == 0.0f) != (was == 0.0f)) {
            was = lift;
            fprintf(stderr, "[TS2-VR] %.3f crouch lift %.3f (owned %d, crouched %u, eye %.3f, standing %.3f, "
                    "bob %.3f %.3f, eye y %.3f, feet y %.3f)\n", ts2_vr_seconds(), (double)lift,
                    g_ts2_vr_crouch_owned, crouched, (double)TS2_MEMF(player + 0xD8), (double)stand,
                    (double)TS2_MEMF(player + 0xE0), (double)TS2_MEMF(player + 0xE4),
                    (double)TS2_MEMF(player + 0x100), (double)TS2_MEMF(player + 0xF4));
        }
    }
}

/* Whether the one gun in the player's hands has a second fire of its own:
 * a second ammo type (weapon+0x18; the S47's grenades are type 16, carried
 * at arms+0xA2C + 4 x type), or a second fire mode (weapon+0x110) that is
 * not the first again -- the pistols' is, and their action 1 only fires
 * them again. Its weapon number, or -1, in *weapon. */
static int ts2_vr_gun_has_alt(uint32_t player, int *weapon)
{
    int w = ts2_vr_hand_weapon(player, 1);
    uint32_t rec, m0, m1;

    if (w < 0)
        w = ts2_vr_hand_weapon(player, 0);
    if (weapon)
        *weapon = w;
    if (w < 0 || !k_ts2_vr.weapons)
        return 0;
    rec = k_ts2_vr.weapons + 0x240u * (uint32_t)w;
    if (!ts2_vr_ok(rec, 0x240))
        return 0;
    if (TS2_MEM32(rec + 0x18))
        return 1;
    m0 = rec + 0x60u;
    m1 = rec + 0x110u;
    /* +4 what the shot spawns (the Grenade Launcher's two kinds of
     * grenade, its modes otherwise alike), +8 pellets, +0x10/+0x14 the
     * refire times; the pistols' two modes are alike in all of them. */
    return TS2_MEM32(m0 + 0x04) != TS2_MEM32(m1 + 0x04) ||
           TS2_MEM32(m0 + 0x08) != TS2_MEM32(m1 + 0x08) ||
           TS2_MEM32(m0 + 0x10) != TS2_MEM32(m1 + 0x10) ||
           TS2_MEM32(m0 + 0x14) != TS2_MEM32(m1 + 0x14);
}

/* The death camera's skip. Dead (movement state 4), the player's update
 * runs sub_00145E10 (USA), which asks the pad (held, returning to
 * k_ts2_dead_skip) for action 2's button (player+0x20: the pad's A) and,
 * where the mode respawns ([0x004AD818] bit 0x10000: Arcade), respawns at
 * once when it is down; otherwise when the timer at player+0xD2C runs out
 * (3 or 10 seconds). In the headset the pad's A is the left controller's
 * X, which nobody looks for when the game shows its body in the third
 * person: there the right A (the next weapon in play), X and either
 * trigger, pressed after the death began, each give action 2's button.
 * A trigger still held from the fight does not: only a new press. Each
 * death camera says in the log what the pad gave and whether a press
 * skipped it. */
extern const uint32_t k_ts2_dead_skip;

static void ts2_vr_dead_skip(uint32_t pad)
{
    static double last_t;
    static int was, said;
    uint32_t player = ts2_vr_player();
    double now = ts2_vr_seconds();
    int down;

    if (!player || pad != TS2_MEM32(player) || !xbox_vr_active())
        return;
    down = xbox_vr_control_down("vr_bind_a_tap") || xbox_vr_control_down("vr_bind_x") ||
           xbox_vr_hand_trigger(0) > 0.6f || xbox_vr_hand_trigger(1) > 0.6f;
    if (now - last_t > 0.5) {
        /* A new death camera: what is held already is not a press. */
        was = down;
        if (said++ < 20)
            fprintf(stderr, "[TS2-VR] %.3f the death camera: the pad gives %08X, action 2 is %08X; "
                    "a press of A, X or a trigger skips it\n", now, g_eax, TS2_MEM32(player + 0x20));
    }
    last_t = now;
    if (down && !was) {
        g_eax |= TS2_MEM32(player + 0x20);
        if (said < 40) {
            said++;
            fprintf(stderr, "[TS2-VR] %.3f the death camera skipped by a press\n", now);
        }
    }
    was = down;
}

static void ts2_vr_pad_query(void (*query)(void), int pressed)
{
    uint32_t pad = TS2_MEM32(g_esp + 4);
    uint32_t caller = TS2_MEM32(g_esp), mask = TS2_MEM32(g_esp + 8);

    query();
    if (k_ts2_dead_skip && caller == k_ts2_dead_skip && !pressed && xbox_vr_enabled()) {
        ts2_vr_dead_skip(pad);
        return;
    }
    if (k_ts2_vr_crouch[0] && (caller == k_ts2_vr_crouch[0] || caller == k_ts2_vr_crouch[1])) {
        /* The crouch's own two queries ask nothing else. */
        if (!g_ts2_vr_scene)
            ts2_vr_crouch_query(pad, caller == k_ts2_vr_crouch[0]);
        return;
    }
    if (g_ts2_vr_scene) {
        /* A scene kept in the player's view (ts2_vr_scene_camera): the
         * gun is in hand and the game still runs its weapons, so a pull of
         * the trigger fired during the call (a punch was seen thrown in
         * one). The two fire actions are not given. */
        uint32_t player = ts2_vr_player();
        if (player && pad == TS2_MEM32(player))
            g_eax &= ~(TS2_MEM32(player + 0x18) | TS2_MEM32(player + 0x1C));
        return;
    }
    if (ts2_vr_trace()) {
        /* Research (the handheld's retro games, MapMaker): each place that
         * asks the pad, once per caller, mask and kind, with what it got
         * and the held weapon slot -- what a screen listens for. */
        static uint32_t seen[512][3];
        static int nseen;
        uint32_t arms = ts2_vr_arms(ts2_vr_player());
        int k;
        for (k = 0; k < nseen; k++)
            if (seen[k][0] == caller && seen[k][1] == mask && seen[k][2] == ((uint32_t)pressed | (g_eax ? 2u : 0u)))
                break;
        if (k == nseen && nseen < 512) {
            seen[nseen][0] = caller;
            seen[nseen][1] = mask;
            seen[nseen][2] = (uint32_t)pressed | (g_eax ? 2u : 0u);   /* again when first answered */
            nseen++;
            fprintf(stderr, "[TS2-VR] %.3f pad asked (%s) from %08X: mask %08X, answer %08X; slot %d\n",
                    ts2_vr_seconds(), pressed ? "pressed" : "held", caller, mask, g_eax,
                    arms ? (int)TS2_MEM32(arms + 0xCC) : -1);
        }
    }
    if (ts2_vr_trace() && caller >= 0x00140B00u && caller < 0x00140E10u) {
        /* Research (the sniper's zoom, sub_00140B00 in USA): which buttons
         * the zoom asks about, once per caller and mask. */
        static uint32_t said[16][2];
        int k;
        for (k = 0; k < 16 && said[k][0] && (said[k][0] != caller || said[k][1] != mask); k++)
            ;
        if (k < 16 && !said[k][0]) {
            said[k][0] = caller;
            said[k][1] = mask;
            fprintf(stderr, "[TS2-VR] zoom asks the pad (%s) from %08X: mask %08X, answer %08X\n",
                    pressed ? "pressed" : "held", caller, mask, g_eax);
        }
    }
    if (g_ts2_vr_in_fists && xbox_vr_punch_motion()) {
        /* MOTION: the fists punch by the hands alone, not the triggers. */
        uint32_t player = ts2_vr_player();
        if (player && pad == TS2_MEM32(player))
            g_eax &= ~(TS2_MEM32(player + 0x18) | TS2_MEM32(player + 0x1C));
    }
    if (g_ts2_vr_punch_now && pressed && caller == k_ts2_vr_fists[1]) {
        /* A punch thrown with a hand (ts2_vr_fists): action 0 pressed. */
        uint32_t player = ts2_vr_player();
        if (player && pad == TS2_MEM32(player))
            g_eax |= TS2_MEM32(player + 0x18);
    }
    if (g_ts2_vr_gun_hand == -2 && pad == g_ts2_vr_gun_pad) {
        /* One gun: action 1 (the alternate fire) only from the right grip.
         * The left trigger presses action 1's pad button too (it is the pad's
         * left trigger) and does nothing here (the left hand is the grip
         * that steadies the gun, nothing else). Action 0 as the pad has it. */
        uint32_t player = ts2_vr_player(), asked = g_eax;
        int weapon = -1, has_alt = ts2_vr_gun_has_alt(player, &weapon);
        int grip = xbox_vr_control_down("vr_bind_rgrip");
        int ltrig = xbox_vr_control_down("vr_bind_ltrigger");

        if (ts2_vr_thrown_weapon(player) >= 0 && ts2_vr_throwing_by_hand()) {
            /* THROWING by hand (ts2_vr_throw_frame): the trigger's fire held
             * back, given on the frame it is let go. */
            g_eax &= ~g_ts2_vr_gun_fire;
            if (g_ts2_throw.fire)
                g_eax |= g_ts2_vr_gun_fire;
        }

        if (!grip)
            g_eax &= ~(g_ts2_vr_gun_alt & ~g_ts2_vr_gun_fire);
        if (pressed && grip) {
            /* Why a second fire did not go (no S47 grenades after a
             * camera gun, with the right grip): each
             * press asked for it, what the pad had, what went on, and the
             * gun's carried ammo for its second fire. A few a second at
             * most. */
            static double last;
            static int lines;
            double now = ts2_vr_seconds();
            if (lines < 120 && now - last > 0.3) {
                uint32_t arms = ts2_vr_arms(player), rec = 0, t2 = 0;
                int carried = -1;
                last = now;
                lines++;
                if (weapon >= 0 && k_ts2_vr.weapons) {
                    rec = k_ts2_vr.weapons + 0x240u * (uint32_t)weapon;
                    t2 = ts2_vr_ok(rec, 0x40) ? TS2_MEM32(rec + 0x18) : 0;
                    if (arms && t2 < 64 && ts2_vr_ok(arms + 0xA2Cu + 4u * t2, 4))
                        carried = (int)TS2_MEM32(arms + 0xA2Cu + 4u * t2);
                }
                fprintf(stderr, "[TS2-VR] second fire asked from %08X: grip %d, left trigger %d, gun %d "
                        "(a second fire %d, its ammo type %u, carried %d), pad %08X -> %08X (state %u)\n",
                        caller, grip, ltrig, weapon, has_alt, t2, carried, asked, g_eax,
                        player ? TS2_MEM32(player + TS2P_STATE) : 0u);
            }
        }
        return;
    }
    if (g_ts2_vr_gun_hand >= 0 && pad == g_ts2_vr_gun_pad) {
        int h = g_ts2_vr_gun_hand;
        int on = pressed ? g_ts2_vr_trig_new[h] : g_ts2_vr_trig_held[h];
        int alt = pressed ? g_ts2_vr_grip_new[h] : g_ts2_vr_grip_held[h];

        if (h == 0 && ts2_vr_reload_per_gun()) {
            /* The left gun reloads from the left Y alone (ts2_vr_hand_update;
             * TWO-GUN RELOAD on Per gun. On Both on B the pad's reload is
             * left as it is, and the game reloads both guns from it). */
            int rel = pressed ? g_ts2_vr_rel_new : g_ts2_vr_rel_held;
            uint32_t was = g_eax;
            g_eax = (g_eax & ~g_ts2_vr_gun_reload) | (rel ? g_ts2_vr_gun_reload : 0u);
            if (rel && g_ts2_vr_gun_reload && !(was & g_ts2_vr_gun_reload)) {
                static double last;
                static int lines;
                double now = ts2_vr_seconds();
                if (lines < 60 && now - last > 0.3) {
                    last = now;
                    lines++;
                    fprintf(stderr, "[TS2-VR] left gun reload from the left Y (two guns): gun %d, "
                            "pad %08X\n", ts2_vr_hand_weapon(ts2_vr_player(), 0), g_eax);
                }
            }
        }
        g_eax = (g_eax & ~(g_ts2_vr_gun_fire | g_ts2_vr_gun_alt)) | (on ? g_ts2_vr_gun_fire : 0u) |
                (alt ? g_ts2_vr_gun_alt : 0u);
        if (pressed && alt) {
            static double last;
            static int lines;
            double now = ts2_vr_seconds();
            if (lines < 60 && now - last > 0.3) {
                last = now;
                lines++;
                fprintf(stderr, "[TS2-VR] second fire from the %s hand's grip (two guns): gun %d, "
                        "pad %08X\n", h ? "right" : "left", ts2_vr_hand_weapon(ts2_vr_player(), h), g_eax);
            }
        }
    }
}

static void ts2_vr_pad_held(void (*query)(void)) { ts2_vr_pad_query(query, 0); }
static void ts2_vr_pad_pressed(void (*query)(void)) { ts2_vr_pad_query(query, 1); }

/* VR: punching (the GUN page's PUNCH, MOTION or NATIVE). Unarmed is weapon
 * slot 0 (arms+0xCC 0): it has no entry in the weapon table, and hand 1's
 * update runs the fists' (fists_update, USA sub_000AE6F0, k_ts2_vr_fists)
 * on its record. A punch starts there on the pressed query for action 0
 * (returning to 0x000AEE8A) while none is playing: animation 0xA9 on the
 * fists' instance ([hand1+0x44]+0x3C, its +0x98 or +0xDC), about half a
 * second, its hit tested in its frames [0.2, 1) of half the animation by
 * sweep (sub_00155220, called from 0x000AEBB6 with the shoulder, the fist
 * a frame ago and the fist now, in the world). The arm is player+0xD2E,
 * toggled as each starts (0x2000 to 0x8000 and back; 0x8000 the right arm,
 * by where its arm is drawn), so it is set to the other value first: 0x8000
 * for a left punch.
 *
 * NATIVE: the game's own, from the triggers. MOTION (xbox_vr_punch_motion):
 * a hand thrown forward (xbox_vr_take_punch) starts that arm's punch and
 * the triggers do not; the sweep is given the fist where the controller
 * is (a few centimetres ahead of it), so the punch lands where the hand
 * goes, not where the head looks. */
static int   g_ts2_vr_punch_hand = -1;   /* the VR hand of the punch playing, MOTION */
static unsigned g_ts2_vr_fist_draws;       /* PUNCH_TEST: the fists' draws since the last report */
static int ts2_vr_punch_hand_now(void) { return g_ts2_vr_punch_hand; }
static float g_ts2_vr_fist[2][3], g_ts2_vr_fist_was[2][3];  /* each fist in the world, now and a frame ago */
static int   g_ts2_vr_fist_ok[2];

/* RECOMP_TS2_VR_PUNCH_TEST (without a headset): 1, a punch a second, left,
 * left, right, right, to see the arm chosen against the game's own
 * alternation; 2, MOTION's fists shown (both arms, in their pose). */
static int ts2_vr_punch_test(void)
{
    static int test = -1;

    if (test < 0) {
        const char *v = getenv("RECOMP_TS2_VR_PUNCH_TEST");
        test = v && *v ? atoi(v) : 0;
    }
    return test;
}

/* The fists on the hands (MOTION). At rest the game draws nothing of them:
 * each arm is its own nodes, masked by inst+0x190 (bits 0x2000 the left arm,
 * 0x8000 the right, set by fists_update only while a punch plays). The
 * nodes never move (the model's own pose, both arms reaching ahead): a punch
 * is the whole object moved and turned in the camera's space by fists_update
 * each frame from its timer player+0xD30 (+0x60 back along the view, +0x74
 * the yaw, 180 ahead, +0x58 across), and at rest that leaves it behind the
 * camera (+0x60 about 0.5, yaw 160-170). The nodes are posed by the
 * animation (sub_00016850, [inst+4] + 0x40 node, [[inst]+4] nodes): the idle
 * one (3) holds the arms low, out of sight; a punch's (0xA9) holds both
 * ahead. So the nodes' pose is taken once, six frames into a punch (the
 * first time the fists are wanted, a punch is thrown only for that: not
 * drawn, its sweep reaching nothing), and written over the nodes each time
 * they are posed from then on. The draw's matrices are the nodes
 * times the object's (sub_0014DEA0, at the first draw of a frame, from
 * +0x58/+0x5C/+0x60 and the angles +0x70/+0x74/+0x7C, the rotation kept at
 * +0x224 and made again while +0x1C has bit 0x1000). So for the view model's
 * draw the object is put where a punch has it mid-way (centred, yaw 180) and
 * the instance drawn twice, once per arm, each tagged with its hand: the
 * toolkit puts each fist (its anchor) into that controller. fists_update
 * writes the object again next frame; nothing else reads it. Measured there
 * (RECOMP_VR_DIAG_DUMP, Siberia): the fists' middles at -0.070, -0.299,
 * -0.677 (left) and 0.050, -0.308, -0.668 (right) in the camera's space. */

/* The fists' instance, while they are to be on the hands: player 1
 * unarmed, MOTION (or PUNCH_TEST 2). */
static uint32_t ts2_vr_fists_inst(uint32_t player)
{
    uint32_t arms = ts2_vr_arms(player), obj, inst;

    if (!k_ts2_vr_fists[0] || !arms || TS2_MEM32(arms + 0xCC) != 0 ||
        !(xbox_vr_punch_motion() || ts2_vr_punch_test() == 2))
        return 0;
    obj = TS2_MEM32(player + TS2P_HAND1 + 0x44);
    inst = ts2_vr_ok(obj, 0x40) ? TS2_MEM32(obj + 0x3C) : 0;
    return ts2_vr_ok(inst, 0x1A0) ? inst : 0;
}

/* The fists' object placed for the view model's draw, as above. ARM SWAY on
 * (the VR menu's GUN page; off by default) adds the walk's bob the game
 * gives its guns (player+0x1C8/+0x1CC/+0x1D0); off, the fists are still on
 * the hands. */
static void ts2_vr_fist_place(uint32_t player)
{
    uint32_t fo = TS2_MEM32(player + TS2P_HAND1 + 0x44);
    int arm = xbox_vr_arm_sway();

    if (!ts2_vr_ok(fo, 0x230))
        return;
    TS2_MEMF(fo + 0x58) = arm ? TS2_MEMF(player + 0x1C8) : 0.0f;
    if (arm)
        TS2_MEMF(fo + 0x5C) += TS2_MEMF(player + 0x1CC);
    TS2_MEMF(fo + 0x60) = arm ? TS2_MEMF(player + 0x1D0) : 0.0f;
    TS2_MEMF(fo + 0x70) = 0.0f;
    TS2_MEMF(fo + 0x74) = 180.0f;
    TS2_MEMF(fo + 0x7C) = 0.0f;
    TS2_MEM32(fo + 0x1C) |= 0x1000u;
}

#define TS2_FIST_NODES 64
static float g_ts2_vr_fist_pose[TS2_FIST_NODES * 16];
static int   g_ts2_vr_fist_frames;
static uint32_t g_ts2_vr_fist_model;      /* the model the pose was taken from ([inst]) */

/* An instance's node matrices and their count, or 0. */
static uint32_t ts2_vr_inst_nodes(uint32_t inst, uint32_t *n)
{
    uint32_t model = TS2_MEM32(inst), m = TS2_MEM32(inst + 4);

    if (!ts2_vr_ok(model, 8))
        return 0;
    *n = TS2_MEM32(model + 4);
    if (!*n || *n > TS2_FIST_NODES || !ts2_vr_ok(m, *n * 0x40u))
        return 0;
    return m;
}

/* The nodes in the punch's pose, once it is taken. */
static void ts2_vr_fist_pose_write(uint32_t inst)
{
    uint32_t m, n = 0;

    if (g_ts2_vr_fist_pose_n && (m = ts2_vr_inst_nodes(inst, &n)) && n == g_ts2_vr_fist_pose_n)
        memcpy((void *)(uintptr_t)(m + g_xbox_mem_offset), g_ts2_vr_fist_pose, n * 0x40u);
}

/* An instance's animation (sub_00016850(instance), USA, k_ts2_vr_fists[3]):
 * for the fists on the hands, the pose taken six frames into the first
 * punch, and written over the nodes each time they are posed after. */
static void ts2_vr_fist_anim(void (*anim)(void))
{
    uint32_t inst = TS2_MEM32(g_esp + 4), player, m, n = 0;

    anim();
    if (!(player = ts2_vr_player()) ||
        inst != TS2_MEM32(TS2_MEM32(player + TS2P_HAND1 + 0x44) + 0x3C) ||
        inst != ts2_vr_fists_inst(player))
        return;
    if (g_ts2_vr_fist_pose_n && TS2_MEM32(inst) != g_ts2_vr_fist_model) {
        /* Another character's arms (a new level): its pose taken again,
         * by the same hidden punch -- the last one's nodes on another model
         * would bend its arms wrong. At most once in 30 s, so a model that
         * moved in memory mid-level cannot keep the fists hidden. */
        static double last = -1.0e9;
        double now = ts2_vr_seconds();
        if (now - last > 30.0) {
            last = now;
            fprintf(stderr, "[TS2-VR] the fists' model changed (%08X, was %08X): their pose taken again\n",
                    TS2_MEM32(inst), g_ts2_vr_fist_model);
            g_ts2_vr_fist_pose_n = 0;
            g_ts2_vr_fist_frames = 0;
        }
    }
    if (g_ts2_vr_fist_pose_n) {
        ts2_vr_fist_pose_write(inst);
        return;
    }
    if (TS2_MEM32(inst + 0x98) != 0xA9u || !(m = ts2_vr_inst_nodes(inst, &n)))
        g_ts2_vr_fist_frames = 0;
    else if (++g_ts2_vr_fist_frames == 6) {
        memcpy(g_ts2_vr_fist_pose, (void *)(uintptr_t)(m + g_xbox_mem_offset), n * 0x40u);
        g_ts2_vr_fist_pose_n = n;
        g_ts2_vr_fist_model = TS2_MEM32(inst);
        fprintf(stderr, "[TS2-VR] the fists' pose taken (%u nodes): MOTION's fists on the hands\n", n);
    }
}

/* A VR hand's fist in the world: the controller's front, 6 cm on along its
 * aim, from camera space (x right, y up, z forward, title units) through
 * the view's axes at the eye (as ts2_vr_point_aim). */
/* A point `reach_m` metres ahead of a controller along its aim, in the world. */
static int ts2_vr_hand_world(uint32_t player, int vr_hand, float reach_m, float out[3])
{
    float o[3], d[3], e[3], f[3], u[3], r[3], p[3], reach = reach_m * xbox_vr_world_scale();
    int k;

    if (!xbox_vr_hand_aim(vr_hand, o, d))
        return 0;
    for (k = 0; k < 3; k++) {
        e[k] = ts2_vr_f(player + TS2P_EYE + 4 * k);
        f[k] = ts2_vr_f(player + TS2P_FORWARD + 4 * k);
        u[k] = ts2_vr_f(player + 0x124 + 4 * k);
        p[k] = o[k] + d[k] * reach;
    }
    r[0] = f[1] * u[2] - f[2] * u[1];
    r[1] = f[2] * u[0] - f[0] * u[2];
    r[2] = f[0] * u[1] - f[1] * u[0];
    for (k = 0; k < 3; k++)
        out[k] = e[k] + p[0] * r[k] + p[1] * u[k] + p[2] * f[k];
    return 1;
}

static int ts2_vr_fist_world(uint32_t player, int vr_hand, float out[3])
{
    return ts2_vr_hand_world(player, vr_hand, 0.06f, out);
}

static void ts2_vr_fists(void (*fists)(void))
{
    uint32_t rec = TS2_MEM32(g_esp + 4), player = ts2_vr_player(), obj, inst;
    int h = 0, motion, playing, k, test = ts2_vr_punch_test();

    if (!k_ts2_vr_fists[0] || !player || rec != player + TS2P_HAND1 ||
        !(test || xbox_vr_punch_motion())) {
        fists();                        /* NATIVE, or not playing in VR */
        return;
    }
    motion = xbox_vr_punch_motion() || test == 2;
    for (k = 0; k < 2 && motion; k++) {
        float at[3];
        if (!ts2_vr_fist_world(player, k, at)) {
            g_ts2_vr_fist_ok[k] = 0;
            continue;
        }
        if (!g_ts2_vr_fist_ok[k])       /* first tracked frame: no sweep from nowhere */
            memcpy(g_ts2_vr_fist[k], at, sizeof at);
        memcpy(g_ts2_vr_fist_was[k], g_ts2_vr_fist[k], sizeof at);
        memcpy(g_ts2_vr_fist[k], at, sizeof at);
        g_ts2_vr_fist_ok[k] = 1;
    }
    if (xbox_vr_punch_motion()) {
        h = xbox_vr_take_punch();
    } else if (test == 1) {
        static double next;
        static int n;
        double t = ts2_vr_seconds();
        if (t >= next) {
            next = t + 1.0;
            h = (n++ / 2) % 2 ? XBOX_VR_HAND_RIGHT + 1 : XBOX_VR_HAND_LEFT + 1;
        }
    }
    obj = TS2_MEM32(rec + 0x44);
    inst = ts2_vr_ok(obj, 0x40) ? TS2_MEM32(obj + 0x3C) : 0;
    playing = ts2_vr_ok(inst, 0xE0) &&
              (TS2_MEM32(inst + 0x98) == 0xA9u || TS2_MEM32(inst + 0xDC) == 0xA9u);
    if (!playing) {
        g_ts2_vr_punch_hand = -1;
        g_ts2_vr_fist_capture = 0;
    }
    if (motion && !playing && !g_ts2_vr_fist_pose_n && ts2_vr_ok(inst, 0xE0)) {
        /* No pose for the fists on the hands yet: a punch only to take it,
         * not drawn and reaching nothing (ts2_vr_fist_anim). */
        h = XBOX_VR_HAND_RIGHT + 1;
        g_ts2_vr_fist_capture = 1;
    }
    if (h && !playing && !g_ts2_vr_scene) {
        TS2_MEM16(player + 0xD2E) = (int16_t)(h == XBOX_VR_HAND_LEFT + 1 ? 0x8000 : 0x2000);
        g_ts2_vr_punch_now = 1;
        g_ts2_vr_punch_hand = motion && !g_ts2_vr_fist_capture ? h - 1 : -1;
        if (ts2_vr_trace())
            fprintf(stderr, "[TS2-VR] %.3f a punch thrown with the %s hand\n", ts2_vr_seconds(),
                    h == XBOX_VR_HAND_LEFT + 1 ? "left" : "right");
    }
    g_ts2_vr_in_fists = 1;
    fists();
    g_ts2_vr_in_fists = 0;
    /* The fists' object placed for the frame's draw already here: the
     * matrices it is drawn by can be made before the view model runs. */
    if (ts2_vr_fists_inst(player) && g_ts2_vr_fist_pose_n) {
        ts2_vr_fist_place(player);
        ts2_vr_fist_pose_write(inst);
    }
    if (g_ts2_vr_punch_now && ts2_vr_trace())
        fprintf(stderr, "[TS2-VR] the punch's arm after: %04X\n",
                (unsigned)(uint16_t)TS2_MEM16(player + 0xD2E));
    if (ts2_vr_punch_test()) {
        /* Research: how often the view model draws the fists, and the
         * object's and instance's state, once a second. */
        static double next;
        static unsigned frames;
        double t = ts2_vr_seconds();
        frames++;
        if (t >= next) {
            uint32_t fo = TS2_MEM32(player + TS2P_HAND1 + 0x44);
            next = t + 1.0;
            fprintf(stderr, "[TS2-VR] %.3f fists drawn %u of %u updates; object +1C %08X +58 %.3f +5C %.3f "
                    "+60 %.3f +74 %.1f, instance +190 %08X anim %X/%X, timer %.3f, pose %u\n", t,
                    g_ts2_vr_fist_draws, frames, ts2_vr_ok(fo, 0x80) ? TS2_MEM32(fo + 0x1C) : 0,
                    ts2_vr_ok(fo, 0x80) ? (double)TS2_MEMF(fo + 0x58) : 0.0,
                    ts2_vr_ok(fo, 0x80) ? (double)TS2_MEMF(fo + 0x5C) : 0.0,
                    ts2_vr_ok(fo, 0x80) ? (double)TS2_MEMF(fo + 0x60) : 0.0,
                    ts2_vr_ok(fo, 0x80) ? (double)TS2_MEMF(fo + 0x74) : 0.0,
                    ts2_vr_ok(inst, 0x1A0) ? TS2_MEM32(inst + 0x190) : 0,
                    ts2_vr_ok(inst, 0xE0) ? TS2_MEM32(inst + 0x98) : 0,
                    ts2_vr_ok(inst, 0xE0) ? TS2_MEM32(inst + 0xDC) : 0,
                    (double)TS2_MEMF(player + 0xD30), g_ts2_vr_fist_pose_n);
            g_ts2_vr_fist_draws = 0;
            frames = 0;
        }
    }
    g_ts2_vr_punch_now = 0;
}

/* The punch's sweep (sub_00155220(character, shoulder, fist before, fist
 * now, out, 0), points of three floats in the world): in MOTION, from the
 * punching controller's fist a frame ago to where it is now. */
static void ts2_vr_punch_sweep(void (*sweep)(void))
{
    int h = g_ts2_vr_punch_hand, k;

    if (g_ts2_vr_fist_capture && k_ts2_vr_fists[2] && TS2_MEM32(g_esp) == k_ts2_vr_fists[2]) {
        /* The pose's punch: the fist before and now both at the shoulder. */
        uint32_t sh = TS2_MEM32(g_esp + 8), was = TS2_MEM32(g_esp + 0xC), now = TS2_MEM32(g_esp + 0x10);
        if (ts2_vr_ok(sh, 12) && ts2_vr_ok(was, 12) && ts2_vr_ok(now, 12))
            for (k = 0; k < 3; k++) {
                TS2_MEMF(was + 4u * (uint32_t)k) = TS2_MEMF(sh + 4u * (uint32_t)k);
                TS2_MEMF(now + 4u * (uint32_t)k) = TS2_MEMF(sh + 4u * (uint32_t)k);
            }
    }
    if (h >= 0 && k_ts2_vr_fists[2] && TS2_MEM32(g_esp) == k_ts2_vr_fists[2] &&
        g_ts2_vr_fist_ok[h]) {
        uint32_t was = TS2_MEM32(g_esp + 0xC), now = TS2_MEM32(g_esp + 0x10);
        if (ts2_vr_ok(was, 12) && ts2_vr_ok(now, 12))
            for (k = 0; k < 3; k++) {
                TS2_MEMF(was + 4u * (uint32_t)k) = g_ts2_vr_fist_was[h][k];
                TS2_MEMF(now + 4u * (uint32_t)k) = g_ts2_vr_fist[h][k];
            }
    }
    sweep();
}

/* VR: hitting with the gun in hand (the GUN page's GUN MELEE, on with PUNCH
 * MOTION): a held gun hits enemies as a punch does, as GoldenEye VR's do.
 * The game has no such hit: a gun only fires. A hand holding a gun thrown
 * forward as a punch is (xbox_vr_take_punch), or swung fast any way
 * (xbox_vr_take_swing: across, a slap with its side), swings it for a
 * quarter of a second, and each frame
 * its path -- the gun's front, 18 cm ahead of the controller, a frame ago and
 * now -- is swept as the fists' punch sweeps a fist (sub_00155220: the
 * attacker's character, the shoulder, the fist before and now, the point
 * hit); the first character it meets is hit as fists_update hits after its
 * sweep (USA 0x000AEBBB-0x000AED4B, k_ts2_vr_melee_fn): the hit's effect at
 * the point (sub_0002CD80, 0.25), the damage record's defaults (sub_00051B40)
 * with the target, the attacker twice, the point, the way from the shoulder
 * to the gun, and the fists' own 1.0, 0.7 and 1.3; then the damage
 * (sub_000540C0). The amount is the punch's: its strength times 0.4, or 0.2
 * when a character facing more than 60 degrees from the attacker's way is
 * hit (sub_00142190 between their headings, +0x74) -- double from behind --
 * and 8 (out cold) in game mode 4 when the one hit cannot see the attacker
 * (sub_0005DC80). The strength is the weakest punch's (0.4 x 3), which a
 * character's own punch only ever adds to (its stat over the swing's time);
 * RECOMP_TS2_VR_MELEE_POWER sets another (research).
 * RECOMP_TS2_VR_MELEE_TEST=1 (research, no headset): a swing straight ahead
 * of the eye every two seconds, logged. */
static int ts2_vr_melee_test(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("RECOMP_TS2_VR_MELEE_TEST");
        on = v && *v && strcmp(v, "0") != 0;
    }
    return on;
}

/* A game function called from here: cdecl, its arguments in C order, none
 * of the guest's registers changed by the call; its eax. */
static uint32_t ts2_call(void (*fn)(void), int n, const uint32_t *args)
{
    uint32_t eax = g_eax, ecx = g_ecx, edx = g_edx, ebx = g_ebx, esi = g_esi, edi = g_edi, ret;
    int k;

    for (k = n - 1; k >= 0; k--) {
        g_esp -= 4;
        TS2_MEM32(g_esp) = args[k];
    }
    g_esp -= 4;
    TS2_MEM32(g_esp) = 0;               /* return address: none */
    fn();
    g_esp += 4u * (uint32_t)n;          /* the callee popped the return; the caller pops the arguments */
    ret = g_eax;
    g_eax = eax; g_ecx = ecx; g_edx = edx; g_ebx = ebx; g_esi = esi; g_edi = edi;
    return ret;
}

static uint32_t ts2_f2u(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

/* The gun hand `vh`'s swing from `was` to `now` (world): 1 when it hit. */
static int ts2_vr_melee_hit(uint32_t player, uint32_t chr, int vh, const float was[3], const float now[3])
{
    uint32_t keep = g_esp, base, sh, bf, nw, out, dir, rec, target, args[6];
    float e[3], u[3], f[3], r[3], d[3], len, power = 1.2f, mult, dmg;
    double s = xbox_vr_world_scale();
    int k;
    static int lines;

    {
        const char *v = getenv("RECOMP_TS2_VR_MELEE_POWER");
        if (v && *v && atof(v) > 0.0)
            power = (float)atof(v);
    }
    for (k = 0; k < 3; k++) {
        e[k] = ts2_vr_f(player + TS2P_EYE + 4 * k);
        f[k] = ts2_vr_f(player + TS2P_FORWARD + 4 * k);
        u[k] = ts2_vr_f(player + 0x124 + 4 * k);
    }
    r[0] = f[1] * u[2] - f[2] * u[1];
    r[1] = f[2] * u[0] - f[0] * u[2];
    r[2] = f[0] * u[1] - f[1] * u[0];
    g_esp = (g_esp - 0x100u) & ~15u;    /* room on the guest's stack for the calls' points and record */
    base = g_esp;
    sh = base;
    bf = base + 0x10;
    nw = base + 0x20;
    out = base + 0x30;
    dir = base + 0x40;
    rec = base + 0x50;
    for (k = 0; k < 3; k++) {
        /* The shoulder: a quarter of a metre under the eye, to the gun's side. */
        float side = (float)((vh == XBOX_VR_HAND_RIGHT ? 0.18 : -0.18) * s);
        TS2_MEMF(sh + 4u * (uint32_t)k) = e[k] - (float)(0.25 * s) * u[k] + side * r[k];
        TS2_MEMF(bf + 4u * (uint32_t)k) = was[k];
        TS2_MEMF(nw + 4u * (uint32_t)k) = now[k];
        TS2_MEMF(out + 4u * (uint32_t)k) = now[k];
    }
    args[0] = chr; args[1] = sh; args[2] = bf; args[3] = nw; args[4] = out; args[5] = 0;
    target = ts2_call(k_ts2_vr_melee_fn[0], 6, args);
    if (!target || (int32_t)TS2_MEM32(k_ts2_vr_melee[0]) <= 0 || !ts2_vr_ok(target, 0x80)) {
        g_esp = keep;
        return 0;
    }
    args[0] = out; args[1] = ts2_f2u(0.25f); args[2] = chr;
    ts2_call(k_ts2_vr_melee_fn[1], 3, args);            /* the hit's effect */
    for (k = 0; k < 3; k++)
        d[k] = now[k] - TS2_MEMF(sh + 4u * (uint32_t)k);
    len = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    for (k = 0; k < 3; k++)
        TS2_MEMF(dir + 4u * (uint32_t)k) = len > 1e-6f ? d[k] / len : f[k];
    for (k = 0; k < 0x60; k += 4)
        TS2_MEM32(rec + (uint32_t)k) = 0;
    args[0] = rec;
    ts2_call(k_ts2_vr_melee_fn[2], 1, args);            /* the record's defaults */
    TS2_MEM32(rec + 0x00) = target;
    TS2_MEM32(rec + 0x04) = chr;
    TS2_MEM32(rec + 0x08) = chr;
    TS2_MEM32(rec + 0x14) = 0;
    TS2_MEM32(rec + 0x18) = 0;
    TS2_MEM32(rec + 0x24) = out;
    TS2_MEM32(rec + 0x2C) = dir;
    TS2_MEMF(rec + 0x30) = 1.0f;
    TS2_MEMF(rec + 0x40) = 0.7f;
    TS2_MEMF(rec + 0x44) = 1.3f;
    mult = TS2_MEMF(k_ts2_vr_melee[3]);                 /* 0.4 */
    if (TS2_MEM32(target + 0xC) == 8) {
        double a;
        args[0] = TS2_MEM32(chr + 0x74);
        args[1] = TS2_MEM32(target + 0x74);
        ts2_call(k_ts2_vr_melee_fn[3], 2, args);        /* the turn between their headings, on st0 */
        a = g_fp_stack[g_fp_top];
        g_fp_top = (g_fp_top + 1u) & 7u;
        if (!(fabs(a) < (double)TS2_MEMF(k_ts2_vr_melee[4])))   /* 60 */
            mult = TS2_MEMF(k_ts2_vr_melee[2]);                 /* 0.2 */
    }
    dmg = mult * power;
    if (TS2_MEM32(k_ts2_vr_melee[1]) == 4) {
        args[0] = target; args[1] = chr + 0x58; args[2] = 0;
        if (ts2_call(k_ts2_vr_melee_fn[4], 3, args) == 0)
            dmg = 8.0f;                                 /* unseen: out cold */
    }
    TS2_MEMF(rec + 0x1C) = dmg;
    args[0] = rec;
    ts2_call(k_ts2_vr_melee_fn[5], 1, args);            /* the damage */
    g_esp = keep;
    ts2_hap_pulse(vh, 0.9f, 0.06f, 80.0f, "gun hit");
    if (lines++ < 60)
        fprintf(stderr, "[TS2-VR] %.3f gun melee: the %s hand's gun hit %08X (kind %u) for %.2f\n",
                ts2_vr_seconds(), vh == XBOX_VR_HAND_RIGHT ? "right" : "left", target,
                TS2_MEM32(target + 0xC), (double)dmg);
    return 1;
}

/* Once a frame, from hand 1's update while a gun is held in either hand. */
static void ts2_vr_gun_melee(uint32_t player)
{
    static int active = -1, ok[2];
    static double until, test_next;
    static float was[2][3], at_now[2][3];
    double t = ts2_vr_seconds();
    int test = ts2_vr_melee_test(), k, h = 0;
    uint32_t chr;

    if (!k_ts2_vr_melee_fn[0] || !player || !(test || xbox_vr_gun_melee()) ||
        (ts2_vr_hand_weapon(player, 0) < 0 && ts2_vr_hand_weapon(player, 1) < 0)) {
        active = -1;
        ok[0] = ok[1] = 0;
        return;
    }
    chr = TS2_MEM32(player + TS2P_CHR);
    if (!ts2_vr_ok(chr, 0x80))
        return;
    for (k = 0; k < 2; k++) {
        float p[3];
        if (test) {
            /* Ahead of the eye: 30 cm out to 110 over a swing's quarter second. */
            double s = xbox_vr_world_scale(), q = active >= 0 ? (t - (until - 0.25)) / 0.25 : 0.0;
            int j;
            for (j = 0; j < 3; j++)
                p[j] = ts2_vr_f(player + TS2P_EYE + 4 * j) +
                       (float)((0.3 + 0.8 * (q < 0 ? 0 : q > 1 ? 1 : q)) * s) *
                       ts2_vr_f(player + TS2P_FORWARD + 4 * j);
        } else if (!ts2_vr_hand_world(player, k, 0.18f, p)) {
            ok[k] = 0;
            continue;
        }
        if (!ok[k])
            memcpy(at_now[k], p, sizeof p);
        memcpy(was[k], at_now[k], sizeof p);
        memcpy(at_now[k], p, sizeof p);
        ok[k] = 1;
    }
    if (test) {
        if (t >= test_next) {
            test_next = t + 2.0;
            h = XBOX_VR_HAND_RIGHT + 1;
            fprintf(stderr, "[TS2-VR] %.3f gun melee test: a swing\n", t);
        }
    } else {
        /* A jab (as a punch) or a swing any way (a slap with its side). */
        h = xbox_vr_take_punch();
        if (!h)
            h = xbox_vr_take_swing();
    }
    if (h) {
        int vh = h - 1;
        if (ts2_vr_hand_weapon(player, vh == XBOX_VR_HAND_RIGHT ? 1 : 0) >= 0) {
            active = vh;
            until = t + 0.25;
        }
    }
    if (active < 0)
        return;
    if (t > until || !ok[active]) {
        active = -1;
        return;
    }
    if (ts2_vr_melee_hit(player, chr, active, was[active], at_now[active]))
        active = -1;
}

/* VR: MapMaker's cursor follows the gun hand on the virtual screen.
 * MapMaker moves its cursor from the stick once a frame (USA sub_00086E80,
 * k_ts2_vr_cursor): it adds to two 16.16 positions in its editor's state
 * ([0x4AE668] + 0x30 across, + 0x34 down), and draws the cursor's point at
 * their whole parts plus the screen's origin ([0x483F28] + 0, + 0x14), the
 * shape drawn about it (000FEFD0). After the stick's move the position is
 * set to where the hand points, so the stick does nothing while it does;
 * the trigger is A there (Place Tile), held while held. */
static double g_ts2_vr_cursor_drawn = -1.0;  /* when MapMaker's cursor was last drawn */

/* MapMaker's editor overlay, which draws the cursor (USA sub_000FECD0,
 * k_ts2_vr_cursor[2]; the cursor at 000FEFD0). The stick's move above also
 * runs on the front end's menus, where no cursor is drawn: taken there, the
 * menu pointer's dot went (seen in the headset). The pointer is the
 * cursor only while this has drawn it lately. */
static void ts2_vr_cursor_draw(void (*draw)(void))
{
    g_ts2_vr_cursor_drawn = ts2_vr_seconds();
    draw();
}

static void ts2_vr_cursor_move(void (*move)(void))
{
    uint32_t ed, scr;
    float x, y;

    move();
    if (!k_ts2_vr_cursor[0] || g_ts2_vr_cursor_drawn < 0.0 ||
        ts2_vr_seconds() - g_ts2_vr_cursor_drawn > 0.2)
        return;
    if (!xbox_vr_enabled()) {
        /* RECOMP_TS2_VR_CURSOR_TEST=x,y: put it there without a headset,
         * to check the position against where the cursor is drawn. */
        static int test = -1;
        static float tx, ty;
        if (test < 0) {
            const char *v = getenv("RECOMP_TS2_VR_CURSOR_TEST");
            test = v && sscanf(v, "%f,%f", &tx, &ty) == 2;
        }
        if (!test)
            return;
        x = tx;
        y = ty;
    } else if (!xbox_vr_screen_cursor(&x, &y)) {
        return;
    }
    ed = TS2_MEM32(k_ts2_vr_cursor[0]);
    scr = TS2_MEM32(k_ts2_vr_cursor[1]);
    if (!ts2_vr_ok(ed, 0x38) || !ts2_vr_ok(scr, 0x18))
        return;
    x -= (float)(int32_t)TS2_MEM32(scr);
    y -= (float)(int32_t)TS2_MEM32(scr + 0x14);
    if (x < 0.0f) x = 0.0f;
    if (y < 0.0f) y = 0.0f;
    if (x > 639.0f) x = 639.0f;
    if (y > 479.0f) y = 479.0f;
    TS2_MEM32(ed + 0x30) = (uint32_t)(int32_t)(x * 65536.0f);
    TS2_MEM32(ed + 0x34) = (uint32_t)(int32_t)(y * 65536.0f);
}

/* The hand (0 or 1) whose first-person model `inst` is, or -1. */
static int ts2_vr_vm_hand(uint32_t player, uint32_t inst)
{
    int h;

    for (h = 0; h < 2; h++) {
        uint32_t obj = TS2_MEM32(ts2_vr_hand_record(player, h) + TS2H_OBJECT);

        if (ts2_vr_ok(obj, 0x40) && TS2_MEM32(obj + TS2O_INSTANCE) == inst)
            return h;
    }
    return -1;
}

/* Where hand h's model sits in front of the camera, from its weapon. */
static int ts2_vr_vm_point(uint32_t player, int h, float p[3])
{
    int w = ts2_vr_hand_weapon(player, h), k;
    uint32_t at;

    if (w < 0 || !k_ts2_vr.weapons)
        return 0;
    at = k_ts2_vr.weapons + TS2W_SIZE * (uint32_t)w + TS2W_VIEW_POS;
    for (k = 0; k < 3; k++)
        p[k] = ts2_vr_f(at + 4u * (uint32_t)k);
    if (h == 0)
        p[0] = -p[0];
    return 1;
}

/* ── VR: the HUD's own ammo counters, each on its gun ────────────────────
 *
 * The game's own ammo counter, as it is, anchored to each gun rather than on
 * the HUD's flat plane. The HUD (USA sub_000C92F0) draws one per hand,
 * sub_000BF0A0(arms, 0, hand, gun, side): hand 0 (the second gun of a pair)
 * at the bottom left, hand 1 at the bottom right, laid out from that corner
 * of its viewport less the HUD's insets, piece by piece inward (the carried
 * number, the ammo's icon, the clip's bars, a gauge), the spent rounds
 * falling from the bars. In VR, with the HUD page's AMMO ON GUN, each call
 * is drawn as always but every piece it draws is put on a small plane beside
 * that hand's gun (XBOX_D3D8_2D_GUN_*, xbox_vr_set_gun_hud): the corner it
 * is laid out from at a point beside the back of the gun, so it grows inward
 * over the gun's side. When it cannot be (the gun up at the eye, the menu or
 * the wheel open, the hand untracked) it is the HUD's, as before.
 *
 * The spent rounds: one ring of eight a player, which every call draws and
 * counts down whole -- with two guns, each round fell from both counters
 * at twice the speed. So each round is credited to the hand whose call
 * made it (ts2_vr_hud_round), and the other hand's are hidden for a call
 * and put back after; a hand whose counter is no longer drawn has its
 * rounds dropped. RECOMP_TS2_VR_AMMO_TEST=1 (research): the same without a
 * headset (the placements, the rounds), for the PC's logs. */
static int g_ts2_hud_hand = -1;                 /* the hand whose counter is drawing */
static int g_ts2_round_hand[8] = { 1, 1, 1, 1, 1, 1, 1, 1 };   /* XBOX_VR_HAND_*: who made each */
static unsigned g_ts2_round_made;               /* rounds made by this call (bits) */
static unsigned g_ts2_hud_seen[2];              /* the frame each hand's counter last drew */
static unsigned g_ts2_hud_gate;                 /* the frame a counter last drew on its gun */

static int ts2_vr_ammo_test(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("RECOMP_TS2_VR_AMMO_TEST");
        on = v && *v && strcmp(v, "0") != 0;
    }
    return on;
}

/* A spent round made, sub_000BDD80, into the slot the ring's cursor names. */
static void ts2_vr_hud_round(void (*make)(void))
{
    /* Player 1's only: the cursor is every player's, the ring each one's. */
    if (k_ts2_vr.hud_round_cursor && k_ts2_vr.current &&
        TS2_MEM32(k_ts2_vr.current) == ts2_vr_player()) {
        unsigned slot = TS2_MEM32(k_ts2_vr.hud_round_cursor) & 7u;
        g_ts2_round_hand[slot] = g_ts2_hud_hand >= 0 ? g_ts2_hud_hand : XBOX_VR_HAND_RIGHT;
        g_ts2_round_made |= 1u << slot;
    }
    make();
}

static void ts2_vr_hud_ammo(void (*widget)(void), void (*batch_flush)(void))
{
    uint32_t player = ts2_vr_player(), hand = TS2_MEM32(g_esp + 0xC), side = TS2_MEM32(g_esp + 0x14);
    uint32_t caller = TS2_MEM32(g_esp), ring;
    float keep[8];
    unsigned hidden = 0;
    int vh, place = 0, i;

    vh = !player ? -1 : hand == player + TS2P_HAND1 ? XBOX_VR_HAND_RIGHT :
         hand == player + TS2P_HAND0 ? XBOX_VR_HAND_LEFT : -1;
    if (vh < 0 || !k_ts2_vr.hud_rounds || !k_ts2_vr.viewport || !k_ts2_vr.hud_insets ||
        (caller != k_ts2_vr.hud_calls[0] && caller != k_ts2_vr.hud_calls[1]) ||
        TS2_MEM32(k_ts2_vr.current) != player ||
        !((ts2_vr_stereo_now() && xbox_vr_gun_hud_wanted()) || ts2_vr_ammo_test())) {
        widget();
        return;
    }
    /* Back after a stretch off the gun (paused, AMMO ON GUN off, a scene,
     * a camera): neither counter stopped then, so neither hand's rounds go. */
    if (g_ts2_hud_gate + 1u < g_ts2_hud_frame)
        g_ts2_hud_seen[0] = g_ts2_hud_seen[1] = g_ts2_hud_frame;
    g_ts2_hud_gate = g_ts2_hud_frame;
    /* The other hand's rounds out of this call: hidden while its counter
     * still draws (this frame or the last), else gone with it. */
    ring = k_ts2_vr.hud_rounds + 0x140u * TS2_MEM32(player + 4);
    for (i = 0; i < 8; i++) {
        uint32_t t = ring + 0x28u * (uint32_t)i;
        keep[i] = TS2_MEMF(t);
        if (keep[i] > 0.0f && g_ts2_round_hand[i] != vh) {
            TS2_MEMF(t) = 0.0f;
            if (g_ts2_hud_seen[!vh] + 1u >= g_ts2_hud_frame)
                hidden |= 1u << i;
        }
    }
    g_ts2_hud_seen[vh] = g_ts2_hud_frame;
    /* The corner it is laid out from, as the game works it out
     * (sub_000BF0A0: right less the right inset for side 1, left plus the
     * left inset for side 0; the bottom less the bottom inset), to a point
     * beside the back of the gun. */
    {
        uint32_t vp = TS2_MEM32(k_ts2_vr.viewport), ins = k_ts2_vr.hud_insets;
        float p[3], at[3], x, y;
        if (ts2_vr_ok(vp, 0x1C) && ts2_vr_vm_point(player, vh == XBOX_VR_HAND_RIGHT, p)) {
            x = side ? (float)((int32_t)TS2_MEM32(vp + 4) - (int32_t)TS2_MEM32(ins + 8))
                     : (float)((int32_t)TS2_MEM32(vp) + (int32_t)TS2_MEM32(ins));
            y = (float)((int32_t)TS2_MEM32(vp + 0x18) - (int32_t)TS2_MEM32(ins + 0xC));
            at[0] = p[0] + (vh == XBOX_VR_HAND_RIGHT ? -0.02f : 0.02f);
            at[1] = p[1] + 0.05f;
            at[2] = p[2] + 0.02f;
            if (xbox_vr_set_gun_hud(vh, x, y, at) || ts2_vr_ammo_test())
                place = vh == XBOX_VR_HAND_RIGHT ? TS2_UI_GUN_RIGHT : TS2_UI_GUN_LEFT;
        }
    }
    /* Drawn as always, every piece under the gun's placement: what was
     * queued before goes first under its own, and both of the engine's
     * queues are drawn before the placement is let go. */
    if (place) {
        ts2_ui_flush(batch_flush);
        ts2_ui_flush(batch_flush);
        g_ts2_gun_hud = place;
    }
    g_ts2_hud_hand = vh;
    g_ts2_round_made = 0;
    widget();
    g_ts2_hud_hand = -1;
    if (place) {
        ts2_ui_flush(batch_flush);
        ts2_ui_flush(batch_flush);
        g_ts2_gun_hud = 0;
    }
    for (i = 0; i < 8; i++)
        if ((hidden & (1u << i)) && !(g_ts2_round_made & (1u << i)))
            TS2_MEMF(ring + 0x28u * (uint32_t)i) = keep[i];
}

/* ── VR: the HUD's health ring and radar, on the wrist ──────────────────
 *
 * The game's own health and armour and its radar on the off hand's wrist,
 * raised to look at like a watch, with sizes in the menu.
 * The in-level HUD (USA sub_000C92F0) draws both as one call each:
 *   - the ring, sub_000C9250: the health (left) and armour (right) arcs of
 *     the character's ring record (+0x218), one 2:1 ellipse round the
 *     viewport's middle (vp+8, vp+0x1C), 337.2 x 170 px a side with one
 *     player; drawn only while the record's +0x140 (seconds, float) is above
 *     0, which the game sets to 2 s on any change of a segment -- a hit, a
 *     pickup -- and fades.
 *   - the radar, sub_000BF8F0: R 35 px (30 with vp+0x30), its middle 1.1 R
 *     in from the viewport's right less the HUD's right inset and R below
 *     its top (vp+0x14) and top inset; only where the game has one (Arcade,
 *     not Story). Its call keeps each player's blips: never skipped, only
 *     hidden.
 * In VR, with the HUD page's WRIST HUD, each is drawn as always under a
 * wrist placement (XBOX_D3D8_2D_WRIST_A/B, xbox_vr_set_wrist_hud): its
 * middle at the wrist's point, its width the slot's size there -- the
 * radar inside the ring, as a watch's face. The ring is kept lit for the
 * call while it is on the raised wrist (+0x140 at least 1.4 s: full, put
 * back after). Lowered, it is left out (WHEN LOWERED Hidden) or the HUD's,
 * as before (In view). RECOMP_TS2_VR_WRIST_TEST=1 (research): on the wrist
 * without a headset, for the PC's logs; =2 also kept lit. */
static int ts2_vr_wrist_test(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("RECOMP_TS2_VR_WRIST_TEST");
        on = v && *v ? atoi(v) : 0;
    }
    return on;
}

static void ts2_vr_hud_wrist(void (*draw)(void), void (*batch_flush)(void), int slot)
{
    uint32_t player = ts2_vr_player(), caller = TS2_MEM32(g_esp), vp, ins, rec = 0;
    int test = ts2_vr_wrist_test(), r, place;
    float x, y, w, keep = 0.0f;
    static int said[2];

    if (!player || !k_ts2_vr.viewport || !k_ts2_vr.hud_insets || !k_ts2_vr.wrist_calls[slot] ||
        caller != k_ts2_vr.wrist_calls[slot] || TS2_MEM32(k_ts2_vr.current) != player ||
        !((ts2_vr_stereo_now() && xbox_vr_wrist_hud_wanted()) || test)) {
        draw();
        return;
    }
    vp = TS2_MEM32(k_ts2_vr.viewport);
    ins = k_ts2_vr.hud_insets;
    if (!ts2_vr_ok(vp, 0x34)) {
        draw();
        return;
    }
    if (slot == 0) {
        x = (float)(int32_t)TS2_MEM32(vp + 8);
        y = (float)(int32_t)TS2_MEM32(vp + 0x1C);
        w = 2.0f * 337.2f;
    } else {
        float R = TS2_MEM32(vp + 0x30) ? 30.0f : 35.0f;
        x = (float)((int32_t)TS2_MEM32(vp + 4) - (int32_t)TS2_MEM32(ins + 8)) - 1.1f * R;
        y = (float)((int32_t)TS2_MEM32(vp + 0x14) + (int32_t)TS2_MEM32(ins + 4)) + R;
        w = 2.2f * R;
    }
    r = xbox_vr_set_wrist_hud(slot, x, y, w);
    if (test)
        r = 1;
    if (!said[slot]) {
        said[slot] = 1;
        fprintf(stderr, "[TS2-VR] wrist HUD %s: its middle (%.1f, %.1f), %.1f px across (viewport %d %d %d %d, "
                "middle %d %d, small %u; insets %d %d %d %d)\n", slot ? "radar" : "ring", (double)x, (double)y,
                (double)w, (int32_t)TS2_MEM32(vp), (int32_t)TS2_MEM32(vp + 4), (int32_t)TS2_MEM32(vp + 0x14),
                (int32_t)TS2_MEM32(vp + 0x18), (int32_t)TS2_MEM32(vp + 8), (int32_t)TS2_MEM32(vp + 0x1C),
                TS2_MEM32(vp + 0x30), (int32_t)TS2_MEM32(ins), (int32_t)TS2_MEM32(ins + 4),
                (int32_t)TS2_MEM32(ins + 8), (int32_t)TS2_MEM32(ins + 0xC));
    }
    if (r == 0) {
        draw();
        return;
    }
    place = r > 0 ? TS2_UI_WRIST_A + slot : TS2_UI_HIDDEN;
    if (slot == 0 && r > 0 && test != 1) {
        uint32_t chr = TS2_MEM32(player + 0x1BC);
        rec = ts2_vr_ok(chr, 0x21C) ? TS2_MEM32(chr + 0x218) : 0;
        if (rec && ts2_vr_ok(rec, 0x144)) {
            keep = TS2_MEMF(rec + 0x140);
            if (!(keep >= 1.4f))
                TS2_MEMF(rec + 0x140) = 1.4f;
        } else
            rec = 0;
    }
    ts2_ui_flush(batch_flush);
    ts2_ui_flush(batch_flush);
    g_ts2_gun_hud = place;
    draw();
    ts2_ui_flush(batch_flush);
    ts2_ui_flush(batch_flush);
    g_ts2_gun_hud = 0;
    if (rec)
        TS2_MEMF(rec + 0x140) = keep;
}

static void ts2_vr_view_model(void (*view_model)(void))
{
    static double next_log;
    uint32_t player = ts2_vr_current();
    int test = ts2_vr_gun_test(), h;

    if (!player || player != ts2_vr_player() ||
        (!xbox_vr_enabled() && !test && ts2_vr_punch_test() != 2)) {
        view_model();
        return;
    }
    if (test == TS2_GUN_HIDE) {
        g_esp += 4;                        /* ret */
        return;
    }
    /* Each hand's anchor, from the weapon in it (hand 1 right, hand 0 left). */
    for (h = 0; h < 2; h++) {
        float p[3];

        if (ts2_vr_vm_point(player, h, p))
            xbox_vr_set_gun_anchor(h ? XBOX_VR_HAND_RIGHT : XBOX_VR_HAND_LEFT, p[0], p[1], p[2]);
    }
    /* Unarmed in MOTION: the fists on the hands, each fist the anchor. */
    if (ts2_vr_fists_inst(player) && g_ts2_vr_fist_pose_n) {
        xbox_vr_set_gun_anchor(XBOX_VR_HAND_RIGHT, 0.050f, -0.308f, -0.668f);
        xbox_vr_set_gun_anchor(XBOX_VR_HAND_LEFT, -0.070f, -0.299f, -0.677f);
    }
    g_ts2_vr_vm_log = 0;
    if (test == TS2_GUN_TRACE && ts2_vr_seconds() >= next_log) {
        uint32_t room = 0xC9 + TS2_MEM32(player + 4);

        next_log = ts2_vr_seconds() + 2.0;
        g_ts2_vr_vm_log = 1;
        fprintf(stderr, "[TS2-VR] %.3f view model, player %08X: list %u has %u objects;",
                ts2_vr_seconds(), player, room, TS2_MEM32(0x00496920 + 4 * room));
        for (h = 0; h < 2; h++) {
            uint32_t obj = TS2_MEM32(ts2_vr_hand_record(player, h) + TS2H_OBJECT);
            uint32_t arms = ts2_vr_arms(player);
            uint32_t gun = arms ? TS2_MEM32(arms + (h ? TS2A_GUN1 : TS2A_GUN0) + TS2G_OBJECT) : 0;
            float p[3] = { 0, 0, 0 };

            ts2_vr_vm_point(player, h, p);
            fprintf(stderr, " hand %d: weapon %d at %.3f %.3f %.3f, object %08X (instance %08X), "
                    "gun object %08X;", h, ts2_vr_hand_weapon(player, h),
                    (double)p[0], (double)p[1], (double)p[2], obj,
                    ts2_vr_ok(obj, 0x40) ? TS2_MEM32(obj + TS2O_INSTANCE) : 0, gun);
        }
        fputc('\n', stderr);
        ts2_vr_trace_draw_state("the world's last draw, before the view model");
        {
            const float *k = hle_d3d8_interp_constants() + 58 * 4;
            fprintf(stderr, "[TS2-VR]     world c58 % .6g % .6g % .6g % .6g   c59 % .6g % .6g % .6g % .6g\n",
                    (double)k[0], (double)k[1], (double)k[2], (double)k[3],
                    (double)k[4], (double)k[5], (double)k[6], (double)k[7]);
        }
    }
    {
        /* RECOMP_TS2_VR_OBJ_LOG=<from>,<seconds> (research): hand 1's
         * first-person object's placement words (+0x50..+0x9C) every third
         * frame for that long, from <from> seconds into the run -- how a
         * reload, a draw and a put-away move the gun. */
        static double from = -2.0, until;
        static unsigned n;
        if (from < -1.0) {
            const char *v = getenv("RECOMP_TS2_VR_OBJ_LOG");
            double a = 0.0, b = 0.0;
            from = -1.0;
            if (v && sscanf(v, "%lf,%lf", &a, &b) == 2) {
                from = a;
                until = a + b;
            }
        }
        if (from >= 0.0 && ts2_vr_seconds() >= from && ts2_vr_seconds() <= until && !(n++ % 3)) {
            uint32_t obj = TS2_MEM32(ts2_vr_hand_record(player, 1) + TS2H_OBJECT);
            if (ts2_vr_ok(obj, 0xA0)) {
                uint32_t o;
                fprintf(stderr, "[TS2-VR] obj %.3f w%d", ts2_vr_seconds(), ts2_vr_hand_weapon(player, 1));
                for (o = 0x50; o < 0xA0; o += 4)
                    fprintf(stderr, " %02X:%.4g", o, (double)TS2_MEMF(obj + o));
                fputc('\n', stderr);
            }
        }
    }
    g_ts2_vr_vm_player = player;
    xbox_vr_set_draw_tag(XBOX_VR_TAG_GUN_RIGHT);
    {
        /* The view model skips itself while the camera is zoomed (a test of
         * camera+0x324); in VR the gun carries the scope, so it is drawn at
         * the camera's own field of view and the zoom put back after. */
        uint32_t cam = k_ts2_vr.camera ? TS2_MEM32(k_ts2_vr.camera) : 0;
        float fov = cam ? TS2_MEMF(cam + 0x324) : 60.0f;
        int lift = xbox_vr_active() && cam && fov < 59.5f;

        if (lift)
            TS2_MEMF(cam + 0x324) = 60.0f;
        view_model();
        if (lift)
            TS2_MEMF(cam + 0x324) = fov;
    }
    xbox_vr_set_draw_tag(XBOX_VR_TAG_WORLD);
    g_ts2_vr_vm_player = 0;
}

/* The game's own gun's muzzle in hand h (0: the second gun of a pair), in
 * the view's space (x right, y up, z back), or 0: learned at the weapon's
 * shots (ts2_vr_shot), mirrored across for the second gun as the game
 * places it; else estimated, where the game puts the model, a barrel's
 * length ahead by the kind of gun and a little up. The game itself fills a
 * gun's muzzle (its hand record's +0x00, and the shot object's +0x58) only
 * when it fires: both were zero for a pair of Lugers held unfired (PC, an
 * arcade match). From the model's grip alone the laser sight ran along the
 * stock over the gun (seen in the headset). */
static int ts2_vr_muzzle_view(uint32_t player, int h, float p[3])
{
    if (ts2_muzzle_of(ts2_vr_hand_weapon(player, h), p)) {
        if (h == 0)
            p[0] = -p[0];
        return 1;
    }
    if (ts2_vr_vm_point(player, h, p)) {
        uint32_t arms = ts2_vr_arms(player);
        int kind = arms ? ts2_vr_kind(ts2_vr_slot_name(TS2_MEM32(arms + TS2A_SLOT_HELD)))
                        : XBOX_VR_WHEEL_RIFLES;
        float len = kind == XBOX_VR_WHEEL_PISTOLS ? 0.28f : kind == XBOX_VR_WHEEL_HEAVY ? 0.85f : 0.70f;
        p[1] += 0.04f;
        p[2] -= len;
        return 1;
    }
    return 0;
}

/* A point in the game's view (x right, y up, z back: the eye at
 * player+TS2P_EYE, forward +TS2P_FORWARD, up +0x124) in the world: the
 * inverse of ts2_vr_to_hand's first step. */
static void ts2_vr_view_to_world(uint32_t player, const float v[3], float out[3])
{
    float e[3], fw[3], up[3], rt[3];
    int k;

    for (k = 0; k < 3; k++) {
        e[k] = TS2_MEMF(player + TS2P_EYE + 4u * (uint32_t)k);
        fw[k] = TS2_MEMF(player + TS2P_FORWARD + 4u * (uint32_t)k);
        up[k] = TS2_MEMF(player + 0x124 + 4u * (uint32_t)k);
    }
    rt[0] = fw[1] * up[2] - fw[2] * up[1];
    rt[1] = fw[2] * up[0] - fw[0] * up[2];
    rt[2] = fw[0] * up[1] - fw[1] * up[0];
    for (k = 0; k < 3; k++)
        out[k] = e[k] + v[0] * rt[k] + v[1] * up[k] - v[2] * fw[k];
}

/* The Lasergun's glow at a hand's muzzle (sub_000AF440 in USA, (hand, gun),
 * called by view_model for hand 0 then hand 1 after the guns are drawn;
 * only weapon 15 draws one, while the gun's +0xC8 and +0xCC are above
 * zero): a sprite the game projects itself, depth tested, sized for the
 * camera. Tagged with its hand, and the engine's 2D batch drawn before and
 * after it, so the renderer moves it with that hand's gun (XBOX_VR_TAG_GUN_*,
 * a gun-tagged sprite). Left untagged it was drawn where the game's own gun
 * is, between the hands, in the middle of the view.
 *
 * The game puts it at the hand record's first three floats (the gun's,
 * without a hand object: hand+0x44), the muzzle fire last wrote as a shot
 * left: a point in the world, which need not be where the game's gun is
 * now. The renderer moves a gun-tagged sprite from where the game's gun is
 * to the hand, so a point anywhere else is carried off with it: in the
 * headset the glow hung off to the side of the gun, and swung the other way
 * as the gun turned. For its draw alone the point is the muzzle as the
 * game's gun has it now (ts2_vr_muzzle_view, where the laser sight leaves
 * the barrel), and put back after; the log says how far off the game's own
 * point was.
 *
 * The tag alone did not take it to the gun: the renderer takes a tagged
 * sprite for the gun's only when it is depth tested at the world's depths,
 * and this one is not always, so it was left on the HUD's plane, following
 * the head at the place on the screen where the game's own muzzle is. Its
 * draw also says it belongs at the muzzle (xbox_vr_set_gun_sprites_at_muzzle),
 * and the renderer puts its middle at the muzzle of the gun in the hand
 * whatever depth it was drawn at. */
static void ts2_vr_flash(void (*flash)(void), void (*batch_flush)(void))
{
    uint32_t player = g_ts2_vr_vm_player, hand = TS2_MEM32(g_esp + 4), gun = TS2_MEM32(g_esp + 8), at;
    int tag = xbox_vr_draw_tag(), h, k, moved = 0;
    float keep[3], v[3], p[3];

    if (!player || !xbox_vr_active()) {
        flash();
        return;
    }
    h = hand == player + TS2P_HAND0 ? 0 : 1;
    at = hand && ts2_vr_ok(hand, TS2H_OBJECT + 4) && TS2_MEM32(hand + TS2H_OBJECT) ? hand : gun;
    if (ts2_vr_ok(at, 12) && ts2_vr_muzzle_view(player, h, v)) {
        static unsigned long said;
        float d2 = 0.0f;

        ts2_vr_view_to_world(player, v, p);
        for (k = 0; k < 3; k++) {
            keep[k] = TS2_MEMF(at + 4u * (uint32_t)k);
            d2 += (keep[k] - p[k]) * (keep[k] - p[k]);
            TS2_MEMF(at + 4u * (uint32_t)k) = p[k];
        }
        moved = 1;
        /* How far off the game's own point was (the first 6 with a gun
         * whose glow this is, then one in 600). */
        if (ts2_vr_ok(gun, 0x40) && TS2_MEM32(gun + TS2G_WEAPON) == 15u && (said++ < 6 || said % 600 == 0))
            fprintf(stderr, "[TS2-VR] the Lasergun's glow (hand %d) drawn at its muzzle, view %.3f %.3f "
                    "%.3f: the game's point was %.2f m from it (%lu)\n", h, (double)v[0], (double)v[1],
                    (double)v[2], sqrtf(d2), said);
    }
    ts2_ui_flush(batch_flush);
    xbox_vr_set_draw_tag(h == 0 ? XBOX_VR_TAG_GUN_LEFT : XBOX_VR_TAG_GUN_RIGHT);
    xbox_vr_set_gun_sprites_at_muzzle(1);
    flash();
    ts2_ui_flush(batch_flush);
    xbox_vr_set_gun_sprites_at_muzzle(0);
    xbox_vr_set_draw_tag(tag);
    if (moved)
        for (k = 0; k < 3; k++)
            TS2_MEMF(at + 4u * (uint32_t)k) = keep[k];
}

/* ── VR: the guns' charge, steam and sparks at the gun in the hand ────────
 *
 * The weapons' particles (sparks, steam, smoke, the ElectroTool's and the
 * Lasergun's charge) come from the particle pool's two makers,
 * sub_000B8B30 and sub_000B8CA0 in USA, (type, owner, where, velocity,
 * size): a new particle starts at *where (its +0x00..+0x08) and moves at
 * *velocity (+0x28..+0x30), and from then on it is a sprite in the world
 * (the flame drawer, sub_000B80E0). The weapon code gives three kinds of
 * where:
 *
 *  - a hand record (player+TS2P_HAND0/1) or a gun slot (arms+TS2A_GUN0/1):
 *    its first three floats, the muzzle fire wrote at the gun's last shot
 *    (fire sub_000B0670, the hand's firing start sub_000B35C0, its update
 *    sub_000B52B0 from player_weapons, the fire frame sub_000ACBA0). On a
 *    flat screen the game's gun stays put in the view and that point is
 *    near it. In VR it is where the game's unseen gun was at the last
 *    shot, a metre or two off: the charge and the steam hung off to one
 *    side of the gun in the hand, and stayed there as it moved.
 *  - a point worked out from the game's gun model (the fire frame,
 *    sub_000ACBA0, the hand record its first argument): on the game's
 *    unseen gun.
 *  - anything else (a thrown object's trail, sub_00025920): not the gun's,
 *    left alone.
 *
 * Moved for the spawn to the gun in the hand, through the gun's matrix as
 * the shots are (ts2_vr_to_hand): a hand record's or gun slot's point to
 * the muzzle of the game's gun as it is now (ts2_vr_muzzle_view, where
 * shots and the laser sight leave), a point on the game's gun from where it
 * is on it. Put back after. The velocity is the game's. Their sprites are
 * drawn as the world's (ts2_vr_particles), so the renderer does not move
 * them with the gun a second time.
 *
 * A hand record's point the game has just worked out again (sub_000AC220,
 * ts2_vr_muzzle_now) is taken as it is, as a shot's is: the muzzle of the
 * game's gun as it is posed this frame. The overheat's update (sub_000B52B0)
 * works it out just before it makes the plasma autorifle's steam, two
 * puffs a frame, and the gun is in its overheat pose then: the muzzle learned
 * at the shots, from the gun as it fires, put the steam below the front of
 * the gun in the hand, under the barrel, and not at its end (seen in the
 * headset). */
static int g_ts2_fx_hand = -1;   /* the hand sub_000ACBA0 makes effects for (0: the second gun) */

/* sub_000AC220 in USA, (player, hand, gun, which point): the gun's muzzle
 * point (the weapon's +0x1C0 entry, a point of its first-person model)
 * through the model as it is posed now, into the hand record's first three
 * floats. Fire (0x000B0B87), the hand's firing start (0x000B3B75) and the
 * overheat's update (0x000B5387) call it before they make their effects
 * there. Kept for each of the player's hands: what it wrote, and when (the
 * wall clock). */
static float g_ts2_muzzle_now[2][3];
static double g_ts2_muzzle_now_at[2] = { -1.0, -1.0 };

static void ts2_vr_muzzle_now(void (*muzzle_now)(void))
{
    uint32_t hand = TS2_MEM32(g_esp + 8), player = ts2_vr_player();
    int h, k;

    muzzle_now();
    if (!player || (hand != player + TS2P_HAND0 && hand != player + TS2P_HAND1))
        return;
    h = hand == player + TS2P_HAND1;
    for (k = 0; k < 3; k++)
        g_ts2_muzzle_now[h][k] = TS2_MEMF(hand + 4u * (uint32_t)k);
    g_ts2_muzzle_now_at[h] = ts2_wall_seconds();
}

/* The hand record's point is what sub_000AC220 wrote for it a moment ago
 * (within a tenth of a second): the game's muzzle as its gun is now, not a
 * last shot's. */
static int ts2_vr_muzzle_fresh(uint32_t player, uint32_t at)
{
    int h, k;

    if (at != player + TS2P_HAND0 && at != player + TS2P_HAND1)
        return 0;
    h = at == player + TS2P_HAND1;
    if (g_ts2_muzzle_now_at[h] < 0.0 || ts2_wall_seconds() - g_ts2_muzzle_now_at[h] > 0.1)
        return 0;
    for (k = 0; k < 3; k++)
        if (TS2_MEMF(at + 4u * (uint32_t)k) != g_ts2_muzzle_now[h][k])
            return 0;
    return 1;
}

static void ts2_vr_fx_spawn(void (*spawn)(void))
{
    uint32_t type = TS2_MEM32(g_esp + 4), at = TS2_MEM32(g_esp + 0xC), player = ts2_vr_player(), arms;
    float keep[3], p[3], q[3], v[3], d2 = 0.0f;
    int h = -1, k, from_gun = 0, fresh;

    if (!ts2_vr_live(player) || !ts2_vr_ok(at, 12) || !(arms = ts2_vr_arms(player))) {
        spawn();
        return;
    }
    if (at == player + TS2P_HAND0 || at == arms + TS2A_GUN0)
        h = 0, from_gun = 1;
    else if (at == player + TS2P_HAND1 || at == arms + TS2A_GUN1)
        h = 1, from_gun = 1;
    else
        h = g_ts2_fx_hand;
    if (h < 0) {
        /* Not moved: which particles a held gun leaves where the game made
         * them, and how far that is from the eye (the first 4 of each type
         * for each gun held), to find any that still start away from the
         * gun in the hand. */
        static uint8_t said[64][32];
        int w = ts2_vr_hand_weapon(player, 1);

        if (w >= 0 && w < 64 && type < 32u && said[w][type] < 4) {
            for (k = 0; k < 3; k++)
                d2 += (TS2_MEMF(at + 4u * (uint32_t)k) - TS2_MEMF(player + TS2P_EYE + 4u * (uint32_t)k)) *
                      (TS2_MEMF(at + 4u * (uint32_t)k) - TS2_MEMF(player + TS2P_EYE + 4u * (uint32_t)k));
            said[w][type]++;
            fprintf(stderr, "[TS2-VR] a particle (type %u) left where the game made it, %.2f m from the eye, "
                    "weapon %d held, from %08X (caller %08X) (%u)\n", type, sqrtf(d2), w, at,
                    TS2_MEM32(g_esp), said[w][type]);
            d2 = 0.0f;
        }
        spawn();
        return;
    }
    for (k = 0; k < 3; k++)
        keep[k] = p[k] = TS2_MEMF(at + 4u * (uint32_t)k);
    fresh = from_gun && ts2_vr_muzzle_fresh(player, at);
    if (from_gun && !fresh) {
        if (!ts2_vr_muzzle_view(player, h, v)) {
            spawn();
            return;
        }
        ts2_vr_view_to_world(player, v, p);
    }
    for (k = 0; k < 3; k++)
        d2 += (p[k] - TS2_MEMF(player + TS2P_EYE + 4u * (uint32_t)k)) *
              (p[k] - TS2_MEMF(player + TS2P_EYE + 4u * (uint32_t)k));
    /* Only a point on the game's gun: near the eye. */
    if (!(d2 < 16.0f) ||
        !ts2_vr_to_hand(player, h ? XBOX_VR_HAND_RIGHT : XBOX_VR_HAND_LEFT, p, q, v)) {
        spawn();
        return;
    }
    {
        /* How far the game had it from the gun in the hand (the first 4 of
         * each type for each gun held, then one in 1000). */
        static unsigned long said;
        static uint8_t first[64][32];
        int w = ts2_vr_hand_weapon(player, h);
        float off = 0.0f;
        for (k = 0; k < 3; k++)
            off += (keep[k] - q[k]) * (keep[k] - q[k]);
        said++;
        if ((w >= 0 && w < 64 && type < 32u && first[w][type] < 4 && ++first[w][type]) || said % 1000 == 0) {
            fprintf(stderr, "[TS2-VR] a gun effect (particle type %u, hand %d, weapon %d, from the %s) started "
                    "at the gun in the hand: the game had it %.2f m away (%lu)\n", type, h, w,
                    !from_gun ? "game's gun model" : fresh ? "game's muzzle as its gun is now"
                    : at == player + TS2P_HAND0 || at == player + TS2P_HAND1
                    ? "hand's last shot" : "gun's last shot", sqrtf(off), said);
            if (fresh) {
                /* Against the muzzle learned at the shots: how far the gun's
                 * pose now (the overheat's, for the plasma's steam) moved it. */
                float m[3];
                if (ts2_vr_muzzle_view(player, h, m))
                    fprintf(stderr, "[TS2-VR]   in the view: the game's muzzle now %.3f %.3f %.3f, learned at "
                            "the shots %.3f %.3f %.3f (%.2f m apart)\n", (double)v[0], (double)v[1],
                            (double)v[2], (double)m[0], (double)m[1], (double)m[2],
                            (double)sqrtf((v[0] - m[0]) * (v[0] - m[0]) + (v[1] - m[1]) * (v[1] - m[1]) +
                                          (v[2] - m[2]) * (v[2] - m[2])));
            }
        }
    }
    for (k = 0; k < 3; k++)
        TS2_MEMF(at + 4u * (uint32_t)k) = q[k];
    spawn();
    for (k = 0; k < 3; k++)
        TS2_MEMF(at + 4u * (uint32_t)k) = keep[k];
}

/* The fire frame's effects for a hand (sub_000ACBA0 in USA, (hand, gun),
 * called by the hand's fire frame sub_000B3E10): the points it works out
 * from the game's gun model are that hand's (ts2_vr_fx_spawn). */
static void ts2_vr_fx_fire_frame(void (*fire_frame)(void))
{
    uint32_t hand = TS2_MEM32(g_esp + 4), player = ts2_vr_player();
    int keep = g_ts2_fx_hand;

    if (ts2_vr_live(player))
        g_ts2_fx_hand = hand == player + TS2P_HAND0 ? 0 : hand == player + TS2P_HAND1 ? 1 : -1;
    fire_frame();
    g_ts2_fx_hand = keep;
}

/* The particles' pass (sub_000B8710 in USA, called at 0x00088C70,
 * 0x00088EF1, 0x0008F3B5 and 0x000B92FF): every particle, type by type,
 * through the flame drawer sub_000B80E0, its sprites through the 2D batch
 * (sub_001C98AF draws it). They are all in the world, the guns' own started
 * at the gun in the hand (ts2_vr_fx_spawn), so they are drawn as the
 * world's (xbox_vr_set_world_sprites), the batch drawn before and after so
 * that no one else's sprites share their draws. Without it the renderer
 * took any batch near where the game's own gun is for that gun's muzzle
 * flash and moved it with the gun as well: the plasma autorifle's steam
 * rose from the barrel in the hand, and the puffs that drifted towards
 * where the game's gun would be were moved as far again, nearer the eye
 * than the barrel (seen in the headset, in both eyes). */
static void ts2_vr_particles(void (*particles)(void), void (*batch_flush)(void))
{
    if (!xbox_vr_active()) {
        particles();
        return;
    }
    ts2_ui_flush(batch_flush);
    xbox_vr_set_world_sprites(1);
    particles();
    ts2_ui_flush(batch_flush);
    xbox_vr_set_world_sprites(0);
}

/* Which of the local player's guns an instance drawn outside the view model
 * belongs to: the gun slot's own object (gun+0xA4, which the view model
 * does not draw: it is where the muzzle is read) or the object shots leave
 * from (hand+0xC4). Hand 0 is the second gun, -1 none. */
static int ts2_vr_gun_part_hand(uint32_t inst)
{
    uint32_t player = ts2_vr_player(), arms;
    int h;

    if (!player || !inst || !(arms = ts2_vr_arms(player)))
        return -1;
    for (h = 0; h < 2; h++) {
        uint32_t gun = TS2_MEM32(arms + (h ? TS2A_GUN1 : TS2A_GUN0) + TS2G_OBJECT);
        uint32_t shot = TS2_MEM32(ts2_vr_hand_record(player, h) + 0xC4);

        if (ts2_vr_ok(gun, 0x40) && TS2_MEM32(gun + TS2O_INSTANCE) == inst)
            return h;
        if (ts2_vr_ok(shot, 0x40) && TS2_MEM32(shot + TS2O_INSTANCE) == inst)
            return h;
    }
    return -1;
}

static void ts2_vr_instance_draw(void (*draw)(void), void (*batch_flush)(void))
{
    uint32_t player = g_ts2_vr_vm_player, inst;
    int hand, test;
    float before[12];

    if (!player) {
        /* Parts of the player's guns drawn with the world (the Tommy gun's
         * front sight and the drum's middle, the Luger's barrel tip): on a
         * flat screen they sit on the gun, so nobody sees them apart; in
         * VR, left where the game's own gun is, they floated between the
         * hands. Tagged with their hand, they go with its gun. */
        int h = (xbox_vr_active() || ts2_vr_trace()) ? ts2_vr_gun_part_hand(TS2_MEM32(g_esp + 4)) : -1;

        if (h >= 0) {
            static uint32_t said[8];
            uint32_t i = TS2_MEM32(g_esp + 4);
            int k;

            for (k = 0; k < 8 && said[k] && said[k] != i; k++)
                ;
            if (k < 8 && !said[k]) {
                said[k] = i;
                fprintf(stderr, "[TS2-VR] a part of gun %d drawn with the world (instance %08X, "
                        "layer %u): moved with that hand\n", h, i, TS2_MEM32(g_esp + 8));
            }
            xbox_vr_set_draw_tag(h == 0 ? XBOX_VR_TAG_GUN_LEFT_PART : XBOX_VR_TAG_GUN_RIGHT_PART);
            draw();
            xbox_vr_set_draw_tag(XBOX_VR_TAG_WORLD);
            return;
        }
        draw();
        if (ts2_vr_trace()) {
            /* Research: an instance of the world drawn within a unit of the
             * camera (its model-view's translation, c64-c66 w), once each. */
            static uint32_t near_said[32];
            const float *c = hle_d3d8_interp_constants() + 64 * 4;
            float tx = c[3], ty = c[7], tz = c[11];
            uint32_t i = TS2_MEM32(g_esp + 4);
            int k;

            if (tx * tx + ty * ty + tz * tz < 1.0f) {
                for (k = 0; k < 32 && near_said[k] && near_said[k] != i; k++)
                    ;
                if (k < 32 && !near_said[k]) {
                    near_said[k] = i;
                    fprintf(stderr, "[TS2-VR] near instance %08X (layer %u) at %.3f %.3f %.3f\n",
                            i, TS2_MEM32(g_esp + 8), (double)tx, (double)ty, (double)tz);
                }
            }
        }
        return;
    }
    test = ts2_vr_gun_test();
    inst = TS2_MEM32(g_esp + 4);
    hand = ts2_vr_vm_hand(player, inst);
    if (hand == 1 && inst == ts2_vr_fists_inst(player)) {
        /* MOTION's fists: each arm drawn on its own hand (ts2_vr_fist_place),
         * the arm's mask bit set for its draw. */
        uint32_t ret = TS2_MEM32(g_esp), mask = TS2_MEM32(inst + 0x190);
        int tag = xbox_vr_draw_tag();

        if (!g_ts2_vr_fist_pose_n) {
            g_esp += 4;                    /* ret: the punch that takes the pose is not shown */
            return;
        }
        ts2_vr_fist_place(player);
        g_ts2_vr_fist_draws++;
        /* The game queues its primitives and draws them when the next
         * node's state is set (sub_001C98AF, the batch the 2D layer uses
         * too): a node left in the queue was drawn under the next arm's
         * tag, and the left arm's fist went to the right hand. Each arm's
         * queue is drawn before its tag changes. */
        ts2_ui_flush(batch_flush);
        /* Each arm's pieces with its own hand, whatever they sit nearer:
         * every character's left shoulder has a little ring (a joint piece
         * placed by the clavicle's bone) about midway between the fists,
         * which the toolkit's "nearer gun" rule for a pair of guns gave to
         * the right hand on most models -- a lone ring floating a long way
         * off it (seen on Planet X). The game's mask bits already
         * keep each arm's pieces to its own draw. */
        xbox_vr_set_draw_hand_exact(1);
        TS2_MEM32(inst + 0x190) = (mask & ~0xA000u) | 0x2000u;
        xbox_vr_set_draw_tag(XBOX_VR_TAG_GUN_LEFT);
        draw();
        ts2_ui_flush(batch_flush);
        g_esp -= 4;                       /* the same call again: its return address back */
        TS2_MEM32(g_esp) = ret;
        TS2_MEM32(inst + 0x190) = (mask & ~0xA000u) | 0x8000u;
        xbox_vr_set_draw_tag(XBOX_VR_TAG_GUN_RIGHT);
        draw();
        ts2_ui_flush(batch_flush);
        xbox_vr_set_draw_hand_exact(0);
        TS2_MEM32(inst + 0x190) = mask;
        xbox_vr_set_draw_tag(tag);
        return;
    }
    if ((test == TS2_GUN_HIDE0 && hand == 0) || (test == TS2_GUN_HIDE1 && hand == 1) ||
        (test == TS2_GUN_HIDE_OTHER && hand < 0)) {
        g_esp += 4;                        /* ret */
        return;
    }
    if (g_ts2_vr_vm_log)
        memcpy(before, hle_d3d8_interp_constants() + 64 * 4, sizeof before);
    xbox_vr_set_draw_tag(hand == 0 ? XBOX_VR_TAG_GUN_LEFT : XBOX_VR_TAG_GUN_RIGHT);
    draw();
    if (g_ts2_vr_vm_log) {
        /* c64-c67 hold the model-view's columns: the translation is their w,
         * the model's x and z axes their x and z. */
        const float *c = hle_d3d8_interp_constants() + 64 * 4;

        fprintf(stderr, "[TS2-VR]   instance %08X layer %u hand %d tag %d: model-view %s, "
                "translation %.3f %.3f %.3f, model x axis %.3f %.3f %.3f, z axis %.3f %.3f %.3f\n",
                inst, TS2_MEM32(g_esp + 8), hand, xbox_vr_draw_tag(),
                memcmp(before, c, sizeof before) ? "set" : "not set",
                (double)c[3], (double)c[7], (double)c[11], (double)c[0], (double)c[4],
                (double)c[8], (double)c[2], (double)c[6], (double)c[10]);
        {
            /* The projection (c60-c63) and model-view (c64-c67) as uploaded. */
            const float *p = hle_d3d8_interp_constants() + 60 * 4;
            int r;

            ts2_vr_trace_draw_state("this gun draw");
            /* The program's own screen-space transform (XDK c-38/c-37). */
            fprintf(stderr, "[TS2-VR]     c58 % .6g % .6g % .6g % .6g   c59 % .6g % .6g % .6g % .6g\n",
                    (double)p[-8], (double)p[-7], (double)p[-6], (double)p[-5],
                    (double)p[-4], (double)p[-3], (double)p[-2], (double)p[-1]);
            for (r = 0; r < 4; r++)
                fprintf(stderr, "[TS2-VR]     c%d % .4f % .4f % .4f % .4f   c%d % .4f % .4f % .4f % .4f\n",
                        60 + r, (double)p[r * 4], (double)p[r * 4 + 1], (double)p[r * 4 + 2],
                        (double)p[r * 4 + 3], 64 + r, (double)c[r * 4], (double)c[r * 4 + 1],
                        (double)c[r * 4 + 2], (double)c[r * 4 + 3]);
        }
    }
    xbox_vr_set_draw_tag(XBOX_VR_TAG_GUN_RIGHT);
}

/* ---- 7. Game state ----
 * Once a frame, after present: what is running, for the VR layer's choice
 * of view (the world around the player, or a flat screen for menus and
 * cutscenes). Traced on change. */
/* Once per view, whatever the switches: what the game is doing when a
 * camera's view with the monitor's frame starts (ts2_present) -- a security
 * camera the player looks through, or the cut-away to the other end of a
 * phone call (Chicago), which is to stay in first person. To tell the two
 * apart from the headset's log. */
/* Research (STATUS roadmap 14, turrets by the hands): the player's
 * movement state (+0x158), the camera mode and what the character holds
 * at +0x1444 (a mounted turret, by its mount, sub_0015F800), each time
 * one of them changes, in VR. A turret used in the headset never showed
 * the head view's own turret line (state 7), so which state a turret
 * really is, and whether the head view runs on one, is to come from here.
 * At most 400 lines. */
static void ts2_vr_note_state(void)
{
    static int last_state = -99, lines;
    static uint32_t last_obj = 1, last_mode = 99;
    uint32_t player = ts2_vr_player(), chr, obj = 0, mode, type = 0;
    int state;

    if (!player) {
        last_state = -99;
        return;
    }
    chr = TS2_MEM32(player + TS2P_CHR);
    state = (int)TS2_MEM32(player + TS2P_STATE);
    if (ts2_vr_ok(chr + 0x1444, 4))
        obj = TS2_MEM32(chr + 0x1444);
    mode = k_ts2_vr.camera_mode ? TS2_MEM32(k_ts2_vr.camera_mode) : 99u;
    if ((state == last_state && obj == last_obj && mode == last_mode) || lines >= 400)
        return;
    last_state = state;
    last_obj = obj;
    last_mode = mode;
    lines++;
    if (ts2_vr_ok(obj, 0x10))
        type = TS2_MEM32(obj + 8);
    fprintf(stderr, "[TS2-VR] %.3f player state %d, camera mode %u, character+0x1444 %08X (type %03X), "
            "slot %d, playing %d\n", ts2_vr_seconds(), state, mode, obj, type,
            ts2_vr_arms(player) ? (int)TS2_MEM32(ts2_vr_arms(player) + TS2A_SLOT_HELD) : -1,
            ts2_vr_playing());
}

static void ts2_vr_note_framed_view(void)
{
    uint32_t p = ts2_vr_player();
    /* What the player looks through: the game's HUD (USA sub_000C8A20)
     * draws the monitor's frame from [[[player+0x1BC]+0x124]+0x1444], by its
     * type (+8): 0x239 one way, others (not 0x379) when [[obj+0x124]+8]
     * has bits 1 and 4. Which is a security camera and which the phone's
     * cut-away is what this line is for. */
    /* (Records are on the heap at 0x8xxxxxxx: the checks here took only
     * low addresses, and every line said "looking through 00000000".) */
    uint32_t a = p ? TS2_MEM32(p + 0x1BC) : 0u, b = 0, obj = 0, type = 0, sub = 0, sflags = 0;
    if (ts2_vr_ok(a, 0x128))
        b = TS2_MEM32(a + 0x124);
    if (ts2_vr_ok(b, 0x1448))
        obj = TS2_MEM32(b + 0x1444);
    if (ts2_vr_ok(obj, 0x128)) {
        type = TS2_MEM32(obj + 8);
        sub = TS2_MEM32(obj + 0x124);
        if (ts2_vr_ok(sub, 0xC))
            sflags = TS2_MEM32(sub + 8);
    }
    fprintf(stderr, "[TS2-VR] a framed camera view starts: camera mode %u, flags %08X, "
            "player %08X state %d, ticks %.2f, camera %08X; looking through %08X type %03X "
            "(its +0x124 %08X flags %08X), aiming %u\n",
            k_ts2_vr.camera_mode ? TS2_MEM32(k_ts2_vr.camera_mode) : 0u,
            k_ts2_vr.game_flags ? TS2_MEM32(k_ts2_vr.game_flags) : 0u, p,
            p ? (int)TS2_MEM32(p + TS2P_STATE) : -1,
            k_ts2_vr.ticks ? (double)TS2_MEMF(k_ts2_vr.ticks) : -1.0,
            k_ts2_vr.camera ? TS2_MEM32(k_ts2_vr.camera) : 0u, obj, type, sub, sflags,
            p ? TS2_MEM32(p + 0x884) : 0u);
}

static void ts2_vr_state(void)
{
    static uint32_t last_flags = 0xFFFFFFFFu, last_mode = 0xFFFFFFFFu, last_pstate = 0xFFFFFFFFu;
    static uint32_t last_want = 0xFFFFFFFFu, last_held = 0xFFFFFFFFu, last_player, last_arms;
    static double level_t0;
    uint32_t player = ts2_vr_player(), arms = ts2_vr_arms(player);
    uint32_t flags = TS2_MEM32(k_ts2_vr.game_flags), mode = TS2_MEM32(k_ts2_vr.camera_mode);
    uint32_t pstate = player ? TS2_MEM32(player + TS2P_STATE) : 0xFFFFFFFEu;

    if (player != last_player || arms != last_arms) {
        level_t0 = ts2_vr_seconds();
        g_ts2_vr_have_yaw0 = 0;
        if (arms)
            ts2_vr_give_test(arms);
        if (ts2_vr_trace() && arms) {
            int a;

            ts2_vr_list_weapons(arms);
            ts2_vr_strings_dump();
            /* The action bindings: one game button mask per action. */
            fprintf(stderr, "[TS2-VR] action bindings:");
            for (a = 0; a < 0x28; a++)
                if (TS2_MEM32(player + 0x18 + 4u * (uint32_t)a))
                    fprintf(stderr, " %02X=%X", a, TS2_MEM32(player + 0x18 + 4u * (uint32_t)a));
            fputc('\n', stderr);
        }
        last_player = player;
        last_arms = arms;
    }
    if (ts2_vr_trace() && (flags != last_flags || mode != last_mode || pstate != last_pstate))
        fprintf(stderr, "[TS2-VR] %.3f state: flags %08X camera mode %u player %08X state %d\n",
                ts2_vr_seconds(), flags, mode, player, (int)pstate);
    last_flags = flags; last_mode = mode; last_pstate = pstate;
    if (ts2_vr_trace() && player) {
        /* Research (the sniper's zoom): aim mode (player+0x884), the
         * camera's field of view (+0x324) and the words beside aim mode. */
        static uint32_t last_aim = 0xFFFFFFFFu, last_888 = 0xFFFFFFFFu;
        static float last_fov = -1.0f;
        uint32_t cam = k_ts2_vr.camera ? TS2_MEM32(k_ts2_vr.camera) : 0;
        uint32_t aim = TS2_MEM32(player + 0x884), w888 = TS2_MEM32(player + 0x888);
        float fov = cam ? TS2_MEMF(cam + 0x324) : 0.0f;

        static uint32_t last_c = 0xFFFFFFFFu;
        static float last_t = -1.0f;
        uint32_t pc = TS2_MEM32(player + 0xC);
        float tgt = cam ? TS2_MEMF(cam + 0x328) : 0.0f;
        if (aim != last_aim || w888 != last_888 || fov != last_fov || pc != last_c || tgt != last_t) {
            fprintf(stderr, "[TS2-VR] %.3f aim: +0x884 %08X +0x888 %08X player+0xC %08X camera fov %g "
                    "target %g saved %g range %g..%g; globals %08X %08X\n", ts2_vr_seconds(), aim,
                    w888, pc, (double)fov, (double)tgt,
                    cam ? (double)TS2_MEMF(cam + 0x32C) : 0.0, cam ? (double)TS2_MEMF(cam + 0x330) : 0.0,
                    cam ? (double)TS2_MEMF(cam + 0x334) : 0.0, TS2_MEM32(0x0035680Cu),
                    TS2_MEM32(0x00356810u));
            last_aim = aim; last_888 = w888; last_fov = fov; last_c = pc; last_t = tgt;
            {
                /* The held weapon's zoom (weapon table +0x54 normal, +0x58,
                 * +0x5C the range), for each hand. */
                int hw;
                for (hw = 0; hw < 2; hw++) {
                    int w = ts2_vr_hand_weapon(player, hw);
                    if (w >= 0 && k_ts2_vr.weapons) {
                        uint32_t at = k_ts2_vr.weapons + TS2W_SIZE * (uint32_t)w;
                        fprintf(stderr, "[TS2-VR]   hand %d weapon %d zoom %g %g %g\n", hw, w,
                                (double)TS2_MEMF(at + 0x54), (double)TS2_MEMF(at + 0x58),
                                (double)TS2_MEMF(at + 0x5C));
                    }
                }
            }
        }
    }
    if (!arms)
        return;
    {
        /* A and B on the Touch controllers press whatever pad button the
         * profile has on the game's next-weapon action (0x11; d-pad right
         * in the default setup) and its reload (3; Y): a profile set up
         * otherwise moves them (docs/vr/ts2-game-hooks.md, the action
         * bindings). Followed as the profile changes. The right grip is
         * the alternate fire: action 1, the left trigger in the default
         * setup, which with one gun is that gun's other mode and with two
         * fires the left one (the triggers fire a pair in VR). */
        static const struct { uint32_t mask; const char *name; } k_pad[] = {
            { 0x0002, "rt" }, { 0x0001, "lt" }, { 0x0040, "a" }, { 0x0020, "b" },
            { 0x0080, "x" }, { 0x0010, "y" }, { 0x0008, "black" }, { 0x0004, "white" },
            { 0x1000, "up" }, { 0x4000, "down" }, { 0x8000, "left" }, { 0x2000, "right" },
            { 0x0800, "start" }, { 0x0100, "back" }, { 0x0200, "lthumb" }, { 0x0400, "rthumb" },
        };
        static uint32_t last_next = 0xFFFFFFFFu, last_reload = 0xFFFFFFFFu, last_alt = 0xFFFFFFFFu;
        static int y_own;
        uint32_t next = TS2_MEM32(player + 0x18 + 4u * 0x11), reload = TS2_MEM32(player + 0x18 + 4u * 3);
        uint32_t alt = TS2_MEM32(player + 0x18 + 4u * 1);
        size_t i;

        if (!y_own) {
            /* The left Y presses nothing on the pad: with two guns it is the
             * left gun's reload (ts2_vr_hand_update; TWO-GUN RELOAD on Per
             * gun), otherwise nothing. Unless the player bound it. */
            y_own = 1;
            xbox_vr_title_bind("vr_bind_y", "none");
        }
        if (alt != last_alt) {
            last_alt = alt;
            for (i = 0; i < sizeof k_pad / sizeof k_pad[0]; i++)
                if (alt & k_pad[i].mask) {
                    xbox_vr_title_bind("vr_bind_rgrip", k_pad[i].name);
                    break;
                }
        }
        if (next != last_next || reload != last_reload) {
            last_next = next;
            last_reload = reload;
            for (i = 0; i < sizeof k_pad / sizeof k_pad[0]; i++) {
                if (next & k_pad[i].mask) {
                    xbox_vr_title_bind("vr_bind_a_tap", k_pad[i].name);
                    next = 0;
                }
                if (reload & k_pad[i].mask) {
                    xbox_vr_title_bind("vr_bind_b", k_pad[i].name);
                    reload = 0;
                }
            }
            if (ts2_vr_trace())
                fprintf(stderr, "[TS2-VR] next weapon on pad %X, reload on %X\n",
                        last_next, last_reload);
        }
        {
            /* What each pad button does, for the VR menu's button test: the profile's actions, by name where known
             * (docs/vr/ts2-game-hooks.md, the action bindings), others by
             * number. Redone when any binding changes. */
            static const struct { uint32_t action; const char *name; } k_names[] = {
                { 0x00, "FIRE" }, { 0x01, "ALT FIRE/L GUN" }, { 0x03, "RELOAD" },
                { 0x05, "CROUCH" }, { 0x10, "PREV WEAPON" }, { 0x11, "NEXT WEAPON" },
            };
            static uint32_t last_sum = 0xFFFFFFFFu;
            const char *given[sizeof k_pad / sizeof k_pad[0]];
            char nums[sizeof k_pad / sizeof k_pad[0]][12];
            uint32_t sum = 0, a, m;
            size_t j;

            for (a = 0; a < 0x28; a++)
                sum = sum * 31u + TS2_MEM32(player + 0x18 + 4u * a);
            if (sum != last_sum) {
                last_sum = sum;
                for (i = 0; i < sizeof k_pad / sizeof k_pad[0]; i++)
                    given[i] = NULL;
                for (j = 0; j < sizeof k_names / sizeof k_names[0]; j++) {
                    m = TS2_MEM32(player + 0x18 + 4u * k_names[j].action);
                    for (i = 0; i < sizeof k_pad / sizeof k_pad[0]; i++)
                        if ((m & k_pad[i].mask) && !given[i])
                            given[i] = k_names[j].name;
                }
                for (a = 0; a < 0x28; a++) {
                    m = TS2_MEM32(player + 0x18 + 4u * a);
                    for (i = 0; i < sizeof k_pad / sizeof k_pad[0]; i++)
                        if ((m & k_pad[i].mask) && !given[i]) {
                            snprintf(nums[i], sizeof nums[i], "ACTION %02X", (unsigned)a);
                            given[i] = nums[i];
                        }
                }
                xbox_vr_title_action(NULL, NULL);
                for (i = 0; i < sizeof k_pad / sizeof k_pad[0]; i++)
                    if (given[i])
                        xbox_vr_title_action(k_pad[i].name, given[i]);
                    else if (!strcmp(k_pad[i].name, "start"))
                        xbox_vr_title_action("start", "PAUSE");
            }
        }
    }
    if (ts2_vr_trace()) {
        /* Trace: hand 1's shots since its last reload (+0xD0), on change. */
        static uint32_t last_shots = 0xFFFFFFFFu;
        static uint32_t last_reserve = 0xFFFFFFFFu;
        uint32_t shots = TS2_MEM32(player + TS2P_HAND1 + 0xD0);
        uint32_t reserve = 0;
        int t;

        for (t = 0; t < 8; t++)             /* every ammo type's reserve, summed */
            reserve += TS2_MEM32(arms + 0xA2C + 4u * (uint32_t)t);
        if (shots != last_shots || reserve != last_reserve) {
            fprintf(stderr, "[TS2-VR] %.3f hand 1 shots since reload %u, reserve %u\n",
                    ts2_vr_seconds(), shots, reserve);
            last_shots = shots;
            last_reserve = reserve;
        }
    }
    {
        /* Trace: the player's view axes every ten seconds, which way "right"
         * (+0x130) points against forward and up (the aim depends on it). */
        static double next;
        if (ts2_vr_trace() && ts2_vr_seconds() >= next) {
            float f[3], u[3], r[3], c[3];
            int k;

            next = ts2_vr_seconds() + 10.0;
            for (k = 0; k < 3; k++) {
                f[k] = ts2_vr_f(player + TS2P_FORWARD + 4 * k);
                u[k] = ts2_vr_f(player + 0x124 + 4 * k);
                r[k] = ts2_vr_f(player + 0x130 + 4 * k);
            }
            c[0] = f[1] * u[2] - f[2] * u[1];      /* forward x up */
            c[1] = f[2] * u[0] - f[0] * u[2];
            c[2] = f[0] * u[1] - f[1] * u[0];
            fprintf(stderr, "[TS2-VR] %.3f axes: yaw %.1f forward %.3f %.3f %.3f up %.3f %.3f %.3f "
                    "right %.3f %.3f %.3f; forward x up %.3f %.3f %.3f\n", ts2_vr_seconds(),
                    (double)ts2_vr_f(player + TS2P_YAW), (double)f[0], (double)f[1], (double)f[2],
                    (double)u[0], (double)u[1], (double)u[2], (double)r[0], (double)r[1],
                    (double)r[2], (double)c[0], (double)c[1], (double)c[2]);
        }
    }
    if (ts2_vr_trace() && (TS2_MEM32(arms + TS2A_SLOT_WANT) != last_want ||
                           TS2_MEM32(arms + TS2A_SLOT_HELD) != last_held)) {
        int g0 = (int)TS2_MEM32(arms + TS2A_GUN0 + TS2G_WEAPON);
        int g1 = (int)TS2_MEM32(arms + TS2A_GUN1 + TS2G_WEAPON);

        last_want = TS2_MEM32(arms + TS2A_SLOT_WANT);
        last_held = TS2_MEM32(arms + TS2A_SLOT_HELD);
        fprintf(stderr, "[TS2-VR] %.3f weapon slot wanted %u held %u (%s); guns %d %d\n",
                ts2_vr_seconds(), last_want, last_held, ts2_vr_slot_name(last_held), g0, g1);
    }
    ts2_vr_select_test(arms, ts2_vr_seconds() - level_t0);
    ts2_vr_snap_test(ts2_vr_seconds() - level_t0);
}

/* ---- The sniper's scope ----
 *
 * The sniper rifle zooms in aim mode (the right stick's click, action 4):
 * the player update (sub_001463D0 in USA) eases the camera's field of view
 * camera+0x324 towards a target +0x328 by 2 degrees a frame, and
 * sub_00140B00 moves the target with the d-pad within the range the weapon
 * gave the camera when it was raised (weapon table +0x54 the aim view,
 * +0x58 and +0x5C the range: 17, 30 and 4 degrees for the sniper rifle;
 * sub_000AE6B0 copies them to camera+0x32C..0x334). Seen in Siberia, where
 * the rifle lies at the start.
 *
 * In VR the headset's view never zooms (ts2_camera_setup widens whatever
 * the camera asks for); the zoom goes to the toolkit's scope instead, a
 * third view drawn from the gun hand's aim onto a lens on the gun
 * (xbox_vr_set_scope). The gun hand's stick up and down moves the target,
 * the game's own zoom goes on doing the rest. While it is up the game's own
 * flat sight is not drawn (ts2_vr_scope_overlay), and the gun stays drawn
 * (ts2_vr_view_model): the game hides it while zoomed. */
static int g_ts2_vr_scope;

/* Where a scoped gun's eyepiece is on its first-person model, from the
 * root its weapon places it at (weapon table +0x38, hand 1), in the view's
 * space (x right, y up, z back), and its width. Measured from the model's
 * vertices (Windows, RECOMP_VR_DIAG_DUMP: the scope tube's near end). */
/* And the kind of sight there: a round scope's magnified lens, the SBP90's
 * square sight screen, or the Lasergun's dot sight, a red dot along the aim
 * seen through its glass (xbox_vr_set_scope_sight). */
static const struct { int weapon; float dx, dy, dz, w; int sight; } k_ts2_vr_eyepieces[] = {
    { 6, -0.003f, 0.164f, 0.074f, 0.057f, XBOX_VR_SIGHT_ROUND },   /* the Sniper Rifle */
    /* Chicago's scoped lever-action rifle: its own weapon (7, aim view 10
     * degrees), its model rooted at (0.25, -0.28, -0.46); the eyepiece is
     * a 4 cm disc at the tube's near end (headset dump).
     * Without it the lens sat above the grip, off the scope. */
    { 7, -0.006f, 0.120f, 0.067f, 0.040f, XBOX_VR_SIGHT_ROUND },   /* the Vintage Rifle */
    /* Measured on Windows in an Arcade Custom deathmatch, each model at its
     * weapon's table root. Named here by the weapon slots that hold them
     * (slot 21 Lasergun: weapon 15; slot 30 SBP90 Machinegun: 24; slot 37
     * Crossbow: 36; checked against the slot table, where the first notes
     * had 15 as the Plasma Autorifle, weapon 16, which does not zoom, and 24
     * as the Lasergun): */
    { 15, -0.012f, 0.228f, -0.270f, 0.056f, XBOX_VR_SIGHT_DOT },    /* Lasergun: its dot sight's glass */
    { 24, 0.000f, 0.163f, -0.026f, 0.060f, XBOX_VR_SIGHT_SQUARE },  /* SBP90: the sight screen at its top rear */
    { 36, 0.002f, 0.042f, -0.113f, 0.044f, XBOX_VR_SIGHT_ROUND },   /* Crossbow: its scope's near end */
};

/* The scope is up whenever a gun that zooms is in hand (its weapon gives a
 * range, +0x58 to +0x5C): no button. It starts at the weapon's own aim view
 * (+0x54) and the gun hand's stick zooms within the range. The game's own
 * zoom (aim mode) is not needed and changes nothing here. */
extern void xbox_D3D8VrDiagDumpArm(int id);

/* The zoom-capable weapons (weapon table +0x58/+0x5C a range), assessed
 * in the USA release, named by the slots that hold them: 6 the Sniper
 * Rifle and 7 Chicago's Vintage Rifle have scopes; 15 the Lasergun a dot
 * sight; 24 the SBP90 Machinegun a sight screen; 36 the Crossbow a scope
 * (all measured, above); 10 the Soviet S47 zooms over iron sights, no
 * scope; 27, 31, 38, 41 and 44 are in no weapon slot (the enemies' own:
 * 38 and 44 have no first-person model). The scope is only for a weapon whose
 * eyepiece is known: elsewhere its lens hung in the air above the grip. */
static int ts2_vr_eyepiece_known(int w)
{
    int k;

    for (k = 0; k < (int)(sizeof k_ts2_vr_eyepieces / sizeof k_ts2_vr_eyepieces[0]); k++)
        if (k_ts2_vr_eyepieces[k].weapon == w)
            return 1;
    return 0;
}

/* How far the gun's object is from its place at rest this frame, the view's
 * space (ts2_vr_scope): added to the eyepiece so the lens goes with it. */
static float g_ts2_vr_scope_shift[3];

static void ts2_vr_scope(uint32_t player)
{
    static int last_weapon = -1;
    static float zoom;
    int w = ts2_vr_hand_weapon(player, 1), on = 0, k;
    float a = 60.0f, lo = 0.0f, hi = 0.0f, stick;
    uint32_t at = 0;

    if (w >= 0 && k_ts2_vr.weapons && ts2_vr_eyepiece_known(w)) {
        at = k_ts2_vr.weapons + TS2W_SIZE * (uint32_t)w;
        a = TS2_MEMF(at + 0x54);
        lo = TS2_MEMF(at + 0x58);
        hi = TS2_MEMF(at + 0x5C);
        if (lo > hi) { float t = lo; lo = hi; hi = t; }
        /* A range that narrows the view at all: its narrow end below the
         * normal 60 degrees. Its wide end may be the normal view itself --
         * the SBP90 and the Lasergun zoom 18..60, the Crossbow 25..60 -- so
         * that end is not tested (it was, hi < 59.5, left from an older
         * zoomed test of the camera's, and kept all three scopes down: the
         * SBP90 Machinegun's scope did not show correctly). */
        on = hi - lo > 0.5f && lo > 0.5f && lo < 59.5f;
    }
    {
        /* The gun as the game animates it: hand 1's first-person object,
         * its place (+0x58 across, +0x5C up, +0x60 back, the view's space,
         * the weapon's own view position at rest) and its turns in degrees
         * (+0x70 tilted while the gun is drawn and put away, 67 at most;
         * +0x74 180; +0x7C swinging a few degrees in an idle animation),
         * logged on the PC through Siberia's draw of the sniper rifle, its
         * shots (+0x60 kicked back 2 cm) and an idle while
         * (RECOMP_TS2_VR_OBJ_LOG). The lens follows the place (below); while
         * the gun is tilted the scope is down -- the rifle's own modelled
         * scope shows -- and comes back when it settles, rather than leaving
         * the lens in the air beside a gun that is turning away. */
        static float roll_rest, rest[3], was[3];
        static int roll_known, rest_known, still, roll_weapon = -1;
        uint32_t obj = TS2_MEM32(ts2_vr_hand_record(player, 1) + TS2H_OBJECT);

        g_ts2_vr_scope_shift[0] = g_ts2_vr_scope_shift[1] = g_ts2_vr_scope_shift[2] = 0.0f;
        if (w != roll_weapon) {
            roll_weapon = w;
            roll_known = rest_known = still = 0;
        }
        if (on && ts2_vr_ok(obj, 0x80)) {
            float tilt = TS2_MEMF(obj + 0x70), roll = TS2_MEMF(obj + 0x7C), pos[3], moved = 0.0f;
            int k2;
            for (k2 = 0; k2 < 3; k2++) {
                pos[k2] = TS2_MEMF(obj + 0x58u + 4u * (uint32_t)k2);
                moved += (pos[k2] - was[k2]) * (pos[k2] - was[k2]);
                was[k2] = pos[k2];
            }
            /* Settled -- untilted and still for a few frames -- is where
             * this gun rests, and its roll the one a reload is measured
             * from (learnt from the object, not assumed from the weapon's
             * table: the two need not agree). */
            still = fabsf(tilt) < 1.0f && moved < 1e-8f ? still + 1 : 0;
            if (still >= 8) {
                for (k2 = 0; k2 < 3; k2++)
                    rest[k2] = pos[k2];
                rest_known = 1;
                roll_rest = roll_known ? roll_rest * 0.9f + roll * 0.1f : roll;
                roll_known = 1;
            }
            if (rest_known) {
                float off = 0.0f;
                for (k2 = 0; k2 < 3; k2++) {
                    g_ts2_vr_scope_shift[k2] = pos[k2] - rest[k2];
                    off += g_ts2_vr_scope_shift[k2] * g_ts2_vr_scope_shift[k2];
                }
                if (!(off < 1.0f))              /* not a placement this file knows */
                    g_ts2_vr_scope_shift[0] = g_ts2_vr_scope_shift[1] = g_ts2_vr_scope_shift[2] = 0.0f;
            }
            /* Only the tilt of a draw or a put-away takes the scope down: the
             * roll (+0x7C) also swings by itself while the gun is held still
             * (-2 to -7 degrees and back over a few seconds, the same moment
             * after a level's start with or without a shot, as logged: an
             * idle animation), and a few degrees of it move the lens a
             * centimetre at most. */
            (void)roll_rest;
            if (fabsf(tilt) > 6.0f)
                on = 0;
        }
    }
    if (w != last_weapon) {
        last_weapon = w;
        zoom = a > lo && a < hi ? a : hi;
        /* RECOMP_VR_DIAG_DUMP: the first-person model of each weapon held,
         * once (gun_w<weapon>_...), to measure a scope's eyepiece. */
        if (w >= 0)
            xbox_D3D8VrDiagDumpArm(w);
    }
    if (on && (stick = xbox_vr_scope_stick()) != 0.0f) {
        /* Up zooms in (a narrower view), 30 degrees a second at a full push. */
        zoom -= stick * 30.0f / 60.0f;
        zoom = zoom < lo ? lo : zoom > hi ? hi : zoom;
    }
    if (on != g_ts2_vr_scope || on)
        xbox_vr_set_scope(on, zoom, 60.0f);
    g_ts2_vr_scope = on;
    {
        /* The muzzle the shots leave, for every gun: the scope's view
         * starts there, the laser sight leaves it, and a muzzle flash drawn
         * there goes with the gun to the hand. Learned at a shot (this run,
         * or kept from one before); else, so the laser sight is on whenever
         * a gun is held (as in Resident Evil 4), estimated
         * (ts2_vr_muzzle_view). */
        float p[3];

        if (ts2_vr_muzzle_view(player, 1, p))
            xbox_vr_set_scope_muzzle(1, p[0], p[1], p[2]);
        else
            xbox_vr_set_scope_muzzle(0, 0.0f, 0.0f, 0.0f);
    }
    if (!on)
        return;
    for (k = 0; k < (int)(sizeof k_ts2_vr_eyepieces / sizeof k_ts2_vr_eyepieces[0]); k++)
        if (k_ts2_vr_eyepieces[k].weapon == w) {
            float p[3];
            xbox_vr_set_scope_sight(k_ts2_vr_eyepieces[k].sight);
            if (ts2_vr_vm_point(player, 1, p))
                xbox_vr_set_scope_eyepiece(p[0] + k_ts2_vr_eyepieces[k].dx + g_ts2_vr_scope_shift[0],
                                           p[1] + k_ts2_vr_eyepieces[k].dy + g_ts2_vr_scope_shift[1],
                                           p[2] + k_ts2_vr_eyepieces[k].dz + g_ts2_vr_scope_shift[2],
                                           k_ts2_vr_eyepieces[k].w);
            return;
        }
    xbox_vr_set_scope_sight(XBOX_VR_SIGHT_ROUND);
    xbox_vr_set_scope_eyepiece(0.0f, 0.0f, 0.0f, 0.0f);     /* above the grip */
}

/* The laser sight only for a gun: the slot in hand (arms, held) is not the
 * fists (slot 0, no weapon in hand 1), and its name is not one the weapon
 * wheel files under thrown weapons or gadgets (ts2_vr_kind: grenades,
 * bricks, knives, mines, the remote and the like). */
/* A gun: by the weapon's own record, not the slot's name (the names are
 * text 1584 + slot, which drifts from the slots after the first few: in
 * Siberia the Temporal Uplink, slot 36, read as "Minigun", and the laser
 * showed on it). Not a gun: a weapon whose first fire mode makes
 * nothing (+0x64 -1: the Temporal Uplink, weapon 35), or one thrown or
 * placed (+8 has 0x80: the mines, TNT, the brick). */
static int ts2_vr_laser_gun(uint32_t player, uint32_t arms)
{
    uint32_t slot = TS2_MEM32(arms + TS2A_SLOT_HELD), rec;
    int w = ts2_vr_hand_weapon(player, 1), gun;

    if (slot == 0 || slot >= k_ts2_vr.slot_count || w < 0 || w >= 64 || !k_ts2_vr.weapons)
        return 0;
    rec = k_ts2_vr.weapons + TS2W_SIZE * (uint32_t)w;
    gun = (int32_t)TS2_MEM32(rec + 0x64) >= 0 && !(TS2_MEM32(rec + 8) & 0x80u);
    if (ts2_vr_trace()) {
        static int said = -1;
        if (w != said) {
            said = w;
            fprintf(stderr, "[TS2-VR] laser sight: weapon %d (slot %u), %s\n", w, slot,
                    gun ? "a gun" : "not a gun");
        }
    }
    return gun;
}

/* ---- The lights' glows at their own depth ----
 *
 * A light's glow is queued (add_glow, sub_001C7DA0 in USA: camera, -1,
 * kind, x, y, width, height, colour, all on the screen) by sub_001299F0,
 * which has just worked out the light's world position ([esp+0x58] in its
 * frame, at the call) and its distance from the eye; the queue is drawn
 * later (sub_001C7920), each entry for the current camera as two quads
 * (k_ts2_vr_glow: the glow, then its core). On the screen alone the glow
 * has no depth, so in VR it was put back along its ray at one distance for
 * all (the menu's GLOW DISTANCE): Chicago's lamps sat in front of or behind
 * their lamps. The depth along the view is kept per queued glow here and
 * handed to the renderer as each is drawn (ts2_ui_reserve).
 *
 * The depth is the light's w through the camera's projection, which the
 * caller has just worked out to place the glow (its frame's +0xE8: x, y, z,
 * w of the light's first sample point). Its size, in whole pixels, is
 * f * [frame+0x14] * [mul_at], f the glow's brightness (edi, 0..255) above
 * 40 and [low_at] below; under the widened VR camera that is worked out
 * again unrounded and g_ts2_vr_glow_mul times larger. */
static float    g_ts2_glow_depth[64];
static float    g_ts2_glow_shrink[64];
static float    g_ts2_glow_at[64][2];       /* its middle on the screen, pixels */
static uint32_t g_ts2_glow_cam[64];
static int      g_ts2_glow_n, g_ts2_glow_next, g_ts2_glow_cur = -1;

/* ---- VR's own lights (the VR menu's LIGHTS: VR) ----
 *
 * The game's lights are flat sprites it projects to the screen itself: the
 * glow and its core (add_glow, drawn by sub_001C7920), and the light test's
 * points, which decide how bright a glow is (001C7EFF, in sub_001C7EB0). In
 * stereo those have to be guessed back into the world for each eye, and
 * never were right: on the lamp up close, then following the head. So in VR
 * each light the game would glow is kept as it is queued -- its point in
 * the world (its caller's frame +0x58), its colour, and the glow's size the
 * game gives it at full brightness, as a radius in the world -- and drawn by
 * the renderer as geometry at that point (xbox_D3D8DrawGlows), in each eye
 * like the world and hidden behind it by the depth test, straight after the
 * game's own glows (what is left of them: a muzzle's). The light test's
 * points are not drawn, and every test is answered as all seen
 * (xbox_D3D8SetVisibilityAnswer, from ts2_present), so the game queues
 * every light in range; the depth test does the hiding.
 *
 * RECOMP_TS2_VR_OWN_LIGHTS_TEST=1 (research): the same without a headset,
 * to see the glows on a flat screen against the lamps. */
static XboxD3D8Glow g_ts2_own[64];
static int          g_ts2_own_n;

/* Muzzle flashes as light (VR's own lights, LIGHT POOLS): every shot -- the
 * player's and everyone else's, all through spawn_shot (ts2_vr_shot) --
 * leaves a brief warm light at where it starts, which lights the walls,
 * floor and anyone near it for four frames, fading. No glow: the game
 * draws the flash's own sprite. */
#define TS2_FLASHES      16
#define TS2_FLASH_FRAMES 4
static struct { float pos[3]; int age; } g_ts2_flash[TS2_FLASHES];
static int g_ts2_flash_next;

static void ts2_vr_flash_add(const float pos[3])
{
    int k;

    for (k = 0; k < 3; k++)
        g_ts2_flash[g_ts2_flash_next].pos[k] = pos[k];
    g_ts2_flash[g_ts2_flash_next].age = 1;
    g_ts2_flash_next = (g_ts2_flash_next + 1) % TS2_FLASHES;
}

/* The flashes still burning, into the frame's lights; each a frame older. */
static void ts2_vr_flash_lights(void)
{
    static const float fade[TS2_FLASH_FRAMES] = { 1.0f, 0.65f, 0.35f, 0.12f };
    int i, k;

    for (i = 0; i < TS2_FLASHES; i++) {
        XboxD3D8Glow *g;
        float f;

        if (!g_ts2_flash[i].age)
            continue;
        f = fade[g_ts2_flash[i].age - 1];
        if (++g_ts2_flash[i].age > TS2_FLASH_FRAMES)
            g_ts2_flash[i].age = 0;
        if (g_ts2_own_n >= 64)
            continue;
        g = &g_ts2_own[g_ts2_own_n++];
        for (k = 0; k < 3; k++)
            g->pos[k] = g_ts2_flash[i].pos[k];
        g->radius = 0.3f;
        g->rgb[0] = 1.0f * f;
        g->rgb[1] = 0.72f * f;
        g->rgb[2] = 0.40f * f;
        g->glow = 0.0f;
        g->pool = 4.0f;
        g->pool_gain = 2.5f;
    }
}

static int ts2_vr_own(void)
{
    static int test = -1;

    if (test < 0) {
        const char *v = getenv("RECOMP_TS2_VR_OWN_LIGHTS_TEST");
        test = v && *v && strcmp(v, "0") != 0;
    }
    return k_ts2_vr_lights[0] && (xbox_vr_own_lights() || test);
}

static void ts2_vr_own_keep(uint32_t frame, uint32_t mul_at, uint32_t colour)
{
    XboxD3D8Glow *g;
    float d = TS2_MEMF(frame + 0xF4u), px;
    int k;

    if (g_ts2_own_n >= 64 || !(d > 0.05f && d < 1.0e5f))
        return;
    g = &g_ts2_own[g_ts2_own_n++];
    g->glow = 1.0f;
    g->pool = 0.0f;
    g->pool_gain = 0.0f;
    for (k = 0; k < 3; k++)
        g->pos[k] = TS2_MEMF(frame + 0x58u + 4u * (uint32_t)k);
    /* The game's glow, in its own camera's pixels, at full brightness
     * (f * [frame+0x14] * [mul_at], f the brightness), as a radius in the
     * world at the light's distance: 240 / tan(30 degrees) pixels a unit
     * at a unit away. Drawn at three times that: the game's sprite is a
     * texture brighter at the middle than a plain fan, and at its own size
     * the fan barely showed against the lamp (measured on the PC). */
    px = 126.0f * TS2_MEMF(frame + 0x14u) * TS2_MEMF(mul_at);
    g->radius = 1.5f * px * d / 415.7f * g_ts2_vr_glow_size;
    /* Its colour: the light record's +0x8C with the brightness in its low
     * byte, red in the high one (0xRRGGBBnn), at the console's scale where
     * 0x80 is full (Chicago's lamps: 7E 7E 58, a warm white). */
    g->rgb[0] = (float)((colour >> 24) & 0xFFu) / 128.0f;
    g->rgb[1] = (float)((colour >> 16) & 0xFFu) / 128.0f;
    g->rgb[2] = (float)((colour >> 8) & 0xFFu) / 128.0f;
    if (g->rgb[0] + g->rgb[1] + g->rgb[2] < 0.05f)
        g->rgb[0] = g->rgb[1] = g->rgb[2] = 1.0f;
    /* At the game's own brightness for it (the low byte, 0x80 full): the
     * game fades a light with distance and angle even with every light test
     * answered as seen (Siberia's far floodlights 0x09-0x12). Drawn at full,
     * they washed out the whole view (in the headset). */
    {
        float f = (float)(colour & 0xFFu) / 128.0f;
        f = f > 1.0f ? 1.0f : f;
        for (k = 0; k < 3; k++)
            g->rgb[k] *= f;
    }
    if (ts2_vr_trace()) {
        static int said;
        if (said++ < 12 || said % 300 == 0)
            fprintf(stderr, "[TS2-VR] own light %d at %.2f %.2f %.2f, %.2f deep, radius %.3f, colour %08X\n",
                    g_ts2_own_n - 1, (double)g->pos[0], (double)g->pos[1], (double)g->pos[2],
                    (double)d, (double)g->radius, colour);
    }
}

/* OUTDOOR LIGHTS OUT: in a bright outdoor area the lights are not worth
 * their cost (Siberia ran at 47-57 fps with LIGHTS VR), and the ones inside
 * must not be affected. In a level listed below as bright outdoors, VR's own
 * light at a lamp with open sky above it is not drawn -- no glow, nothing
 * lit around it, and the game's sprite kept back as for every own light. A
 * lamp with anything over it (a ceiling, a roof, a floor above) is drawn as
 * before, wherever the player stands, and so is every muzzle flash.
 *
 * Open sky is the game's own answer: its level ray cast
 * (k_ts2_vr_ray_cast, the one aim mode traces with), straight up from the
 * lamp for 50 m, in the lamp's room, found by the game's room step
 * (k_ts2_vr_room_step) walking from the camera to it. The ray starts 1.5 m
 * in from the lamp toward the camera (half the way when it is nearer than
 * 3 m), out from under the wall it hangs on: from 0.3 m (fb6024f) the lamps
 * on Siberia's walls outside all had "something over it", a hood or the
 * eaves, and were drawn, 0 of 14 out at the start where the build before
 * had 12 (the headset's log; the GPU 17-19 ms a title frame at 0.75
 * resolution). Inside, that point is still under the ceiling: it is on the
 * line the camera sees the lamp along, so in the same space as the camera.
 *
 * The walk goes from room to room through the openings between them, so a
 * walk through a wall ends in the wrong room, and the first version (abfc129)
 * believed it: at Siberia's start, with the camera outside, lamps under the
 * buildings' roofs were walked to in the camera's own room, found under open
 * sky there and left out until the player moved (the headset's log:
 * 12 of 14 out, the same lamps "something over it" from a step further on).
 * So a lamp is judged only on an answer that can be trusted: with nothing
 * between the camera and the lamp (the same ray cast, camera to lamp, in the
 * camera's room), so the walk followed what the eye does. Then open sky above
 * it leaves it out, and anything over it has it drawn for the rest of the
 * level. A lamp not judged yet is drawn, and tried again ten frames on; one
 * left out is cast again when the camera is in another room, and stays out
 * unless something is found over it. At most 16 lamps tried a frame.
 *
 * With the camera itself under open sky, a lamp not judged yet is not
 * drawn either: only the lamps found with something over them are. At
 * Siberia's start and in the open ground past it most lamps were never in
 * the camera's sight by the test above (14-17 of them "not in sight yet",
 * drawn), and their glows were 2 ms of the GPU a title frame there, the
 * frames over the budget (the headset's log). The camera's sky is the same
 * ray cast, straight up from the camera in its own room, every ten frames
 * and when it changes room. Inside (anything over the camera) a lamp not
 * judged yet is drawn as before, so the ones inside are as they were.
 *
 * RECOMP_TS2_VR_OUTDOOR_LIGHTS=0 draws every lamp as before; =2 (research)
 * does this in every level. */
extern void (*const k_ts2_vr_ray_cast)(void);
extern void (*const k_ts2_vr_room_step)(void);
static const uint32_t k_ts2_bright_outdoors[] = {
    35,                                     /* Dam: Siberia, 1990 */
};
#define TS2_LAMPS      256
#define TS2_LAMP_CASTS 16
#define TS2_LAMP_RETRY 10                   /* frames before a lamp not answered is tried again */
enum { TS2_LAMP_UNKNOWN, TS2_LAMP_COVERED, TS2_LAMP_SKY };
static struct { float pos[3]; uint32_t from, room, tried; int state; } g_ts2_lamp[TS2_LAMPS];
static int g_ts2_lamps, g_ts2_lamp_next, g_ts2_lamps_said, g_ts2_lamps_level;
static uint32_t g_ts2_lamp_frame;
/* The camera under open sky (-1 not cast yet), the room and frame of its
 * last cast, and how many changes were said. */
static int g_ts2_cam_sky = -1, g_ts2_cam_said;
static uint32_t g_ts2_cam_room, g_ts2_cam_tried;

static int ts2_vr_bright_outdoors(uint32_t level)
{
    size_t i;

    for (i = 0; i < sizeof k_ts2_bright_outdoors / sizeof k_ts2_bright_outdoors[0]; i++)
        if (k_ts2_bright_outdoors[i] == level)
            return 1;
    return 0;
}

static int ts2_vr_outdoor_mode(void)
{
    static int mode = -1;

    if (mode < 0) {
        const char *v = getenv("RECOMP_TS2_VR_OUTDOOR_LIGHTS");
        mode = v && *v ? atoi(v) : 1;
    }
    return mode;
}

static void ts2_vr_lamps_new_level(uint32_t level)
{
    g_ts2_lamps_level = ts2_vr_bright_outdoors(level);
    g_ts2_lamps = g_ts2_lamp_next = g_ts2_lamps_said = 0;
    g_ts2_cam_sky = -1;
    g_ts2_cam_said = 0;
    if (g_ts2_lamps_level && k_ts2_vr_ray_cast && ts2_vr_outdoor_mode())
        fprintf(stderr, "[TS2-VR] level %u is bright outdoors: lamps under open sky are not drawn "
                "(VR's own lights)\n", level);
}

/* The lamp's room, walked to from the camera (in room `from`), and where
 * its ray starts (s): 0 for none found. *seen: 1 when nothing lies between
 * the camera and that start (the level ray cast, in the camera's room), so
 * that the walk can be believed. */
static uint32_t ts2_vr_lamp_room(uint32_t cam, uint32_t from, const float pos[3], float s[3], int *seen)
{
    const float u = TS2_VR_UNITS_PER_METRE;
    float c[3], dx, dz, h;
    uint32_t at, args[10], room;
    int k;

    for (k = 0; k < 3; k++) {
        c[k] = TS2_MEMF(cam + 0x27C + 4u * (uint32_t)k);
        s[k] = pos[k];
    }
    dx = c[0] - pos[0];
    dz = c[2] - pos[2];
    h = sqrtf(dx * dx + dz * dz);
    if (h > 0.01f * u) {
        float in = (h < 3.0f * u ? 0.5f * h : 1.5f * u) / h;
        s[0] += dx * in;
        s[2] += dz * in;
    }
    g_esp -= 0x20;
    at = g_esp;
    for (k = 0; k < 3; k++) {
        TS2_MEMF(at + 4u * (uint32_t)k) = c[k];
        TS2_MEMF(at + 0x10 + 4u * (uint32_t)k) = s[k] - c[k];
    }
    args[0] = at; args[1] = from; args[2] = at + 0x10; args[3] = 0;
    room = ts2_call(k_ts2_vr_room_step, 4, args);
    /* From the camera to the ray's start, as a segment (the walk may have
     * moved what it was given, so written again). */
    for (k = 0; k < 3; k++) {
        TS2_MEMF(at + 4u * (uint32_t)k) = c[k];
        TS2_MEMF(at + 0x10 + 4u * (uint32_t)k) = s[k] - c[k];
    }
    args[0] = from; args[1] = at; args[2] = at + 0x10;
    for (k = 3; k < 10; k++)
        args[k] = 0;
    *seen = ts2_call(k_ts2_vr_ray_cast, 10, args) == 0;
    g_esp += 0x20;
    return room;
}

/* 1 when the ray from s straight up for 50 m, in the room, hits nothing. */
static int ts2_vr_lamp_sky(uint32_t room, const float s[3])
{
    uint32_t at, args[10];
    int k, sky;

    g_esp -= 0x20;
    at = g_esp;
    for (k = 0; k < 3; k++) {
        TS2_MEMF(at + 4u * (uint32_t)k) = s[k];
        TS2_MEMF(at + 0x10 + 4u * (uint32_t)k) = 0.0f;
    }
    TS2_MEMF(at + 0x14) = 50.0f * TS2_VR_UNITS_PER_METRE;  /* +y is up */
    args[0] = room; args[1] = at; args[2] = at + 0x10;
    for (k = 3; k < 10; k++)
        args[k] = 0;                        /* not endless: as long as the step; no hit wanted back */
    sky = ts2_call(k_ts2_vr_ray_cast, 10, args) == 0;
    g_esp += 0x20;
    return sky;
}

/* Lamp j walked to and cast, from the camera in room `from`, judged only with
 * it in the camera's sight: a walk that went through a wall ends in a wrong
 * room, whose cast says nothing about the lamp either way. Something over it
 * settles it for the level. */
static void ts2_vr_lamp_judge(int j, uint32_t cam, uint32_t from)
{
    const float *pos = g_ts2_lamp[j].pos;
    float s[3];
    int seen = 0, was = g_ts2_lamp[j].state;
    uint32_t room = ts2_vr_lamp_room(cam, from, pos, s, &seen);
    const char *said = NULL;

    g_ts2_lamp[j].from = from;
    g_ts2_lamp[j].tried = g_ts2_lamp_frame;
    if (!room || !seen)
        return;                             /* no room found, or not in sight from here: as it was */
    if (!ts2_vr_lamp_sky(room, s)) {
        g_ts2_lamp[j].state = TS2_LAMP_COVERED;
        said = was == TS2_LAMP_SKY ? "something over it after all, drawn from now on"
                                   : "something over it, drawn";
    } else if (was == TS2_LAMP_UNKNOWN) {
        g_ts2_lamp[j].state = TS2_LAMP_SKY;
        said = "open sky above, in the camera's sight: not drawn";
    }
    g_ts2_lamp[j].room = room;
    if (said && (g_ts2_lamps_said < 40 || ts2_vr_trace())) {
        g_ts2_lamps_said++;
        fprintf(stderr, "[TS2-VR] lamp at %.2f %.2f %.2f, room %u (the camera's %u): %s\n",
                (double)pos[0], (double)pos[1], (double)pos[2], room, from, said);
    }
}

/* The frame's own lights without the lamps under open sky, in a level
 * listed bright outdoors. */
static void ts2_vr_outdoor_lamps(void)
{
    static unsigned frames;
    uint32_t cam, from;
    int i, j, k, n = 0, tries = 0, lamps = 0, out_n = 0, mode = ts2_vr_outdoor_mode();

    if (!mode || (!g_ts2_lamps_level && mode < 2) || !k_ts2_vr_ray_cast || !k_ts2_vr_room_step)
        return;
    cam = k_ts2_vr.camera ? TS2_MEM32(k_ts2_vr.camera) : 0;
    if (!ts2_vr_ok(cam, 0x300))
        return;
    from = TS2_MEM32(cam + 0x294) ? TS2_MEM32(cam + 0x294) : TS2_MEM32(cam + 0x298);
    g_ts2_lamp_frame++;
    if (from && (g_ts2_cam_sky < 0 || from != g_ts2_cam_room ||
                 g_ts2_lamp_frame - g_ts2_cam_tried >= TS2_LAMP_RETRY)) {
        float c[3];
        int sky;
        for (k = 0; k < 3; k++)
            c[k] = TS2_MEMF(cam + 0x27C + 4u * (uint32_t)k);
        sky = ts2_vr_lamp_sky(from, c);
        g_ts2_cam_room = from;
        g_ts2_cam_tried = g_ts2_lamp_frame;
        if (sky != g_ts2_cam_sky && (g_ts2_cam_said < 40 || ts2_vr_trace())) {
            g_ts2_cam_said++;
            fprintf(stderr, "[TS2-VR] outdoor lights: the camera %s (room %u, at %.2f %.2f %.2f)\n",
                    sky ? "under open sky: only lamps with something over them drawn"
                        : "with something over it: lamps not judged yet drawn too",
                    from, (double)c[0], (double)c[1], (double)c[2]);
        }
        g_ts2_cam_sky = sky;
    }
    for (i = 0; i < g_ts2_own_n; i++) {
        XboxD3D8Glow *g = &g_ts2_own[i];
        int out = 0;

        if (g->glow > 0.0f) {               /* a lamp, not a muzzle flash */
            lamps++;
            for (j = 0; j < g_ts2_lamps; j++)
                if (fabsf(g_ts2_lamp[j].pos[0] - g->pos[0]) < 0.25f &&
                    fabsf(g_ts2_lamp[j].pos[1] - g->pos[1]) < 0.25f &&
                    fabsf(g_ts2_lamp[j].pos[2] - g->pos[2]) < 0.25f)
                    break;
            if (j == g_ts2_lamps) {
                if (g_ts2_lamps < TS2_LAMPS) {
                    j = g_ts2_lamps++;
                } else {
                    j = g_ts2_lamp_next;
                    g_ts2_lamp_next = (g_ts2_lamp_next + 1) % TS2_LAMPS;
                }
                for (k = 0; k < 3; k++)
                    g_ts2_lamp[j].pos[k] = g->pos[k];
                g_ts2_lamp[j].state = TS2_LAMP_UNKNOWN;
                g_ts2_lamp[j].from = g_ts2_lamp[j].room = 0;
                g_ts2_lamp[j].tried = g_ts2_lamp_frame - TS2_LAMP_RETRY;
            }
            if (from && tries < TS2_LAMP_CASTS &&
                ((g_ts2_lamp[j].state == TS2_LAMP_UNKNOWN &&
                  g_ts2_lamp_frame - g_ts2_lamp[j].tried >= TS2_LAMP_RETRY) ||
                 (g_ts2_lamp[j].state == TS2_LAMP_SKY && g_ts2_lamp[j].from != from))) {
                tries++;
                ts2_vr_lamp_judge(j, cam, from);
            }
            out = g_ts2_lamp[j].state == TS2_LAMP_SKY ||
                  (g_ts2_cam_sky > 0 && g_ts2_lamp[j].state == TS2_LAMP_UNKNOWN);
        }
        if (out) {
            out_n++;
            continue;
        }
        if (n != i)
            g_ts2_own[n] = *g;
        n++;
    }
    g_ts2_own_n = n;
    if (frames++ % 1200 == 0) {
        int st[3] = { 0, 0, 0 };
        for (j = 0; j < g_ts2_lamps; j++)
            st[g_ts2_lamp[j].state]++;
        fprintf(stderr, "[TS2-VR] outdoor lights: %d of %d lamps not drawn; of %d known, %d with "
                "something over them, %d under open sky, %d not in sight yet (%s); the camera in room "
                "%u, %s\n", out_n, lamps, g_ts2_lamps, st[TS2_LAMP_COVERED], st[TS2_LAMP_SKY],
                st[TS2_LAMP_UNKNOWN], g_ts2_cam_sky > 0 ? "not drawn" : "drawn", from,
                g_ts2_cam_sky > 0 ? "under open sky" : g_ts2_cam_sky == 0 ? "with something over it"
                                                      : "not cast yet");
    }
}

/* The game's glows drawn (sub_001C7920, after the scene; k_ts2_vr_lights[0]):
 * then VR's own, for this camera. */
static void ts2_vr_own_glows(void (*draw)(void))
{
    draw();
    if (ts2_vr_own()) {
        ts2_vr_outdoor_lamps();
        ts2_vr_flash_lights();
    }
    /* Every frame with ambient occlusion on, lights or none (it is drawn
     * by the same pass). */
    if ((g_ts2_own_n || xbox_vr_ao()) && ts2_vr_own()) {
        uint32_t cam = k_ts2_vr.camera ? TS2_MEM32(k_ts2_vr.camera) : 0;
        uint32_t m = ts2_vr_ok(cam, 0x300) ? TS2_MEM32(cam + 0x20C) : 0;
        if (ts2_vr_ok(m, 64)) {
            float vp[16];
            int k;
            for (k = 0; k < 16; k++)
                vp[k] = TS2_MEMF(m + 4u * (uint32_t)k);
            xbox_D3D8DrawGlows(vp, hle_d3d8_interp_constants() + 60 * 4, g_ts2_own, g_ts2_own_n);
        }
    }
    g_ts2_own_n = 0;
}

static void ts2_vr_glow_add(void (*add)(void), uint32_t from_light, uint32_t count_at,
                            uint32_t low_at, uint32_t mul_at)
{
    int i = (int)TS2_MEM32(count_at);
    uint32_t cam = k_ts2_vr.camera ? TS2_MEM32(k_ts2_vr.camera) : 0;
    uint32_t frame = g_esp + 4u + 0x20u;    /* the caller's frame, before its 8 pushes */
    int light = TS2_MEM32(g_esp) == from_light;
    float mul = g_ts2_vr_glow_mul, was = (float)(int32_t)TS2_MEM32(g_esp + 24), size = was;

    if (light && ts2_vr_own()) {
        /* VR's own lights: the light kept for the renderer to draw as
         * geometry (ts2_vr_own_glows), not queued for the game's sprite. */
        ts2_vr_own_keep(frame, mul_at, TS2_MEM32(g_esp + 32));
        g_esp += 4;                         /* ret */
        return;
    }
    if (i == 0)
        g_ts2_glow_next = 0;            /* the frame's first: the queue was emptied */
    if (mul > 1.0f) {
        if (light) {
            float f = g_edi > 0x28u ? (float)g_edi : TS2_MEMF(low_at);
            size = f * TS2_MEMF(frame + 0x14u) * TS2_MEMF(mul_at) * mul;
        } else {
            size = was * mul;           /* another glow (a muzzle's): no finer size known */
        }
        if (!(size >= 0.0f && size < 65536.0f))
            size = was * mul;
        if (light)
            size *= g_ts2_vr_glow_size;
        TS2_MEM32(g_esp + 24) = (uint32_t)(int32_t)(size + 0.5f);
        TS2_MEM32(g_esp + 28) = (uint32_t)(int32_t)(size + 0.5f);
    }
    if (i >= 0 && i < 64) {
        float d = 0.0f, dot = 0.0f;
        int k;

        if (light) {
            d = TS2_MEMF(frame + 0xF4u);
            if (ts2_vr_ok(cam, 0x300))
                for (k = 0; k < 3; k++)
                    dot += (TS2_MEMF(frame + 0x58u + 4u * (uint32_t)k) -
                            TS2_MEMF(cam + 0x27Cu + 4u * (uint32_t)k)) *
                           TS2_MEMF(cam + 0x2E4u + 4u * (uint32_t)k);
        }
        g_ts2_glow_depth[i] = d > 0.05f && d < 1.0e5f ? d : 0.0f;
        /* A lamp's glow is sized by the game from its radius and distance
         * alone (60 / [camera+0x324], never widened): the same pixels at 60
         * degrees as at 170 (a lamp 17.8 m off is 4 at both). Those pixels
         * are the console's, so in the widened camera's it is px_scale as
         * many: grown by mul here for the rounding, it is shrunk by mul and
         * by px_scale (= 1/mul) again. Shrunk by mul alone, every lamp's
         * glow was 1/px_scale times its size: 3x at VIEW WIDTH 120, 20x at
         * 170, great discs over the lamps and whatever passed them. Another
         * glow's (a muzzle's) size follows the camera's own scale. */
        g_ts2_glow_shrink[i] = light ? 1.0f / (mul * mul) : 1.0f / mul;
        if (light && g_ts2_glow_depth[i] > 0.0f && mul > 1.0f) {
            /* Brought in front of its lamp by its own radius (at most 0.3 of
             * the way): it is tested against each eye's depth (the toolkit's
             * vr_glow_depth_test), and at the lamp's middle the lamp's own
             * shade or the wall it hangs on would cut it in half. Its size
             * on the console's screen, 240 / tan(30 degrees) pixels a unit
             * at a unit away. */
            float r = 0.5f * size / mul * g_ts2_glow_depth[i] / 415.7f;
            float most = 0.3f * g_ts2_glow_depth[i];
            g_ts2_glow_depth[i] -= r < most ? r : most;
        }
        g_ts2_glow_at[i][0] = TS2_MEMF(g_esp + 16);
        g_ts2_glow_at[i][1] = TS2_MEMF(g_esp + 20);
        xbox_vr_glow_register(i, g_ts2_glow_at[i][0], g_ts2_glow_at[i][1],
                              g_ts2_glow_depth[i], g_ts2_glow_shrink[i]);
        g_ts2_glow_cam[i] = TS2_MEM32(g_esp + 4);
        g_ts2_glow_n = i + 1;
        if (ts2_vr_trace()) {
            static int said;
            said++;
            if ((said <= 10 || said % 50 == 0) && ts2_vr_ok(cam, 0x300)) {
                /* The light put through the camera's view x projection
                 * (+0x20C, row vectors) and the viewport, to check it lands
                 * where the game queued its glow. */
                uint32_t m = TS2_MEM32(cam + 0x20C), vp = TS2_MEM32(0x00483F28u);
                uint32_t at = frame + 0x58u;
                float w[3], c[4] = { 0, 0, 0, 0 };
                int r, q;
                for (k = 0; k < 3; k++)
                    w[k] = TS2_MEMF(at + 4u * (uint32_t)k);
                if (ts2_vr_ok(m, 64))
                    for (q = 0; q < 4; q++) {
                        for (r = 0; r < 3; r++)
                            c[q] += w[r] * TS2_MEMF(m + 4u * (uint32_t)(r * 4 + q));
                        c[q] += TS2_MEMF(m + 4u * (uint32_t)(12 + q));
                    }
                fprintf(stderr, "[TS2-VR] glow %d queued at screen %.1f %.1f size %d (was %d, x%.1f), "
                        "brightness %u; the light %.2f deep (w), %.2f (along the view), %.2f (its w "
                        "here); projects to %.1f %.1f\n", i, TS2_MEMF(g_esp + 16), TS2_MEMF(g_esp + 20),
                        (int)TS2_MEM32(g_esp + 24), (int)was, (double)mul, light ? (unsigned)g_edi : 0u,
                        (double)d, (double)dot, (double)c[3],
                        c[3] != 0.0f && ts2_vr_ok(vp, 0x28) ? (int32_t)TS2_MEM32(vp + 8) + c[0] / c[3] * (int32_t)TS2_MEM32(vp + 0x10) : 0.0f,
                        c[3] != 0.0f && ts2_vr_ok(vp, 0x28) ? (int32_t)TS2_MEM32(vp + 0x1C) - c[1] / c[3] * (int32_t)TS2_MEM32(vp + 0x24) : 0.0f);
                if (ts2_vr_ok(m, 64) && ts2_vr_ok(vp, 0x28)) {
                    /* The scales the glow is projected with (+0x20C's x and
                     * y columns' lengths) against the world's (c60, c61),
                     * and the viewport it is put on. */
                    const float *p = hle_d3d8_interp_constants() + 60 * 4;
                    float sx = 0.0f, sy = 0.0f;
                    for (r = 0; r < 3; r++) {
                        sx += TS2_MEMF(m + 4u * (uint32_t)(r * 4)) * TS2_MEMF(m + 4u * (uint32_t)(r * 4));
                        sy += TS2_MEMF(m + 4u * (uint32_t)(r * 4 + 1)) * TS2_MEMF(m + 4u * (uint32_t)(r * 4 + 1));
                    }
                    {
                        /* Which way the camera the glow is projected through
                         * looks (w = -z_view: +0x20C's w column is its
                         * forward, the camera looking down -z), against the player's pitch and the head's. */
                        float fx = TS2_MEMF(m + 12), fy = TS2_MEMF(m + 28), fz = TS2_MEMF(m + 44);
                        float fl = sqrtf(fx * fx + fy * fy + fz * fz), hy = 0.0f, hp = 0.0f;
                        xbox_vr_head_angles(&hy, &hp);
                        fprintf(stderr, "[TS2-VR]   glow camera pitch %.1f, player pitch %.1f, head pitch %.1f "
                                "(degrees)\n", fl > 0.0f ? asinf(fy / fl) * 57.29578f : 0.0f,
                                ts2_vr_player() ? ts2_vr_f(ts2_vr_player() + TS2P_PITCH) : 0.0f,
                                hp * 57.29578f);
                    }
                    fprintf(stderr, "[TS2-VR]   glow projected with x %.4f y %.4f, the world's c60 %.4f %.4f %.4f %.4f "
                            "c61 %.4f %.4f %.4f %.4f; viewport %d %d %d %d\n", sqrt(sx), sqrt(sy),
                            (double)p[0], (double)p[1], (double)p[2], (double)p[3], (double)p[4],
                            (double)p[5], (double)p[6], (double)p[7], (int32_t)TS2_MEM32(vp + 8),
                            (int32_t)TS2_MEM32(vp + 0x10), (int32_t)TS2_MEM32(vp + 0x1C),
                            (int32_t)TS2_MEM32(vp + 0x24));
                }
            }
        }
    }
    add();
}

/* As a glow's first quad is reserved: the next queued glow for this camera
 * is the one being drawn (the drawer goes through the queue in order). */
static void ts2_vr_glow_drawn(uint32_t site)
{
    uint32_t cam = k_ts2_vr.camera ? TS2_MEM32(k_ts2_vr.camera) : 0;
    uint32_t id = ts2_vr_ok(cam, 0x300) ? TS2_MEM32(cam + 0x214) : 0xFFFFFFFFu;

    if (site == k_ts2_vr_glow[0]) {
        int i;
        g_ts2_glow_cur = -1;
        for (i = g_ts2_glow_next; i < g_ts2_glow_n; i++)
            if (g_ts2_glow_cam[i] == id) {
                g_ts2_glow_cur = i;
                g_ts2_glow_next = i + 1;
                break;
            }
    }
    xbox_vr_set_glow_depth(g_ts2_glow_cur >= 0 ? g_ts2_glow_depth[g_ts2_glow_cur] : 0.0f);
    /* Shrunk by what it was grown by when it was queued (under whichever
     * camera was set up then). */
    if (g_ts2_glow_cur >= 0 && xbox_vr_enabled())
        xbox_vr_set_sprite_scale(g_ts2_glow_shrink[g_ts2_glow_cur]);
    /* ... about its own middle: the glow and its core are drawn through
     * the game's 2D program, whose draws the renderer cannot measure, and
     * shrunk about a stale middle every lamp's glow was pulled two thirds
     * of the way towards one point. */
    if (g_ts2_glow_cur >= 0)
        xbox_vr_set_glow_mid(1, g_ts2_glow_at[g_ts2_glow_cur][0], g_ts2_glow_at[g_ts2_glow_cur][1]);
    else
        xbox_vr_set_glow_mid(0, 0.0f, 0.0f);
}

/* ---- The Homing Launcher's lock-on markers ----
 *
 * While the Homing Launcher (weapon 14) is held, the HUD's crosshair
 * routine (USA sub_000C83B0, at 0x000C8844) calls sub_000C3E60, which draws
 * a marker on each target being locked: spinning shapes the game places on
 * its flat picture where the target projects. The lock-on keeps six slots
 * in the player record from +0x9C4, 0x90 apart: the target (a character
 * record, from the candidates sub_00143FB0 gathers: arms+0x13D0, health at
 * +0x19C), the lock's progress at +0x9CC. sub_000C3E60 only reads them and
 * draws. In VR those draws, placed by no site, went onto the HUD's plane.
 *
 * Now, in VR, the routine is run once for each target with the other slots
 * emptied, and its pieces are drawn as a light's glow is (TS2_UI_GLOW, the
 * toolkit's VR_EYES_GLOW): put back along their ray at the target's depth
 * in each eye, so the marker sits on the target, faces the player and
 * moves with it. The depth is the target's along the view, from the
 * camera's view x projection (+0x20C, row vectors), brought a little in
 * front of it so the target's own body, tested against each eye's depth,
 * does not cut the marker. The pieces are shrunk as another glow is
 * (1 / the widened camera's scale): the game sizes them in the console's
 * pixels. */
#define TS2_LOCK_SLOTS 6
#define TS2_LOCK_AT    0x9C4u
#define TS2_LOCK_STEP  0x90u

static float g_ts2_lock_mid[2], g_ts2_lock_depth;

/* LOCK-ON OPACITY (the VR menu's HUD page, 0 to 100 percent): how solid the
 * markers are. Their pieces are drawn by two calls, and each colour (the
 * call's argument, a D3DCOLOR, ARGB) is scaled in place before the draw
 * (the caller pops the arguments): the spinning shapes (sub_001C0F18, its
 * third argument, an alpha that rises as the lock fills over a fixed
 * colour) by their alpha alone; the square at the target (sub_001B75A0,
 * its ninth, a fixed alpha of 0x14 over a colour whose last byte the lock
 * changes: drawn added to what is behind it) all four bytes, so that it
 * dims too. */
static void ts2_vr_lock_mark_tint(uint32_t arg, int all)
{
    uint32_t c, k, i, out = 0;

    if (!g_ts2_lock_mark || g_ts2_lock_opacity >= 99.5f)
        return;
    k = g_ts2_lock_opacity > 0.0f ? (uint32_t)(g_ts2_lock_opacity * 2.56f + 0.5f) : 0u;   /* of 256 */
    c = TS2_MEM32(g_esp + arg);
    for (i = 0; i < 32; i += 8) {
        uint32_t b = (c >> i) & 0xFFu;
        if (all || i == 24)
            b = b * k >> 8;
        out |= b << i;
    }
    TS2_MEM32(g_esp + arg) = out;
}

static void ts2_vr_lock_mark_drawn(void)
{
    xbox_vr_set_glow_mid(1, g_ts2_lock_mid[0], g_ts2_lock_mid[1]);
    xbox_vr_set_glow_depth(g_ts2_lock_depth);
    xbox_vr_set_sprite_scale(g_ts2_vr_glow_mul > 1.0f ? 1.0f / g_ts2_vr_glow_mul : 1.0f);
}

/* Where the target projects on the game's screen (pixels) and how deep it
 * is along the view (units): 0 if it is behind the camera or not known. */
static int ts2_vr_lock_target(uint32_t chr, float *x, float *y, float *depth)
{
    uint32_t cam = k_ts2_vr.camera ? TS2_MEM32(k_ts2_vr.camera) : 0;
    uint32_t m, vp;
    float w[3], c[4] = { 0, 0, 0, 0 };
    int q, r;

    if (!ts2_vr_ok(chr, 0x64) || !ts2_vr_ok(cam, 0x300))
        return 0;
    m = TS2_MEM32(cam + 0x20C);
    vp = TS2_MEM32(0x00483F28u);
    if (!ts2_vr_ok(m, 64) || !ts2_vr_ok(vp, 0x28))
        return 0;
    w[0] = TS2_MEMF(chr + 0x58);
    w[1] = TS2_MEMF(chr + 0x5C) + 1.2f;     /* the body's upper half, not the feet */
    w[2] = TS2_MEMF(chr + 0x60);
    for (q = 0; q < 4; q++) {
        for (r = 0; r < 3; r++)
            c[q] += w[r] * TS2_MEMF(m + 4u * (uint32_t)(r * 4 + q));
        c[q] += TS2_MEMF(m + 4u * (uint32_t)(12 + q));
    }
    if (!(c[3] > 0.1f && c[3] < 1.0e5f))
        return 0;
    *x = (float)(int32_t)TS2_MEM32(vp + 8) + c[0] / c[3] * (float)(int32_t)TS2_MEM32(vp + 0x10);
    *y = (float)(int32_t)TS2_MEM32(vp + 0x1C) - c[1] / c[3] * (float)(int32_t)TS2_MEM32(vp + 0x24);
    *depth = c[3] - (c[3] > 2.0f ? 0.6f : 0.3f * c[3]);
    return 1;
}

static void ts2_vr_lock_marks(void (*marks)(void))
{
    uint32_t player = TS2_MEM32(0x00497100u), held[TS2_LOCK_SLOTS];
    int i, j, drawn = 0;
    static int said;

    if (!xbox_vr_enabled() || !ts2_vr_ok(player, TS2_LOCK_AT + TS2_LOCK_STEP * TS2_LOCK_SLOTS)) {
        marks();
        return;
    }
    for (i = 0; i < TS2_LOCK_SLOTS; i++)
        held[i] = TS2_MEM32(player + TS2_LOCK_AT + TS2_LOCK_STEP * (uint32_t)i);
    for (i = 0; i < TS2_LOCK_SLOTS; i++) {
        if (!held[i] || !ts2_vr_lock_target(held[i], &g_ts2_lock_mid[0], &g_ts2_lock_mid[1],
                                            &g_ts2_lock_depth))
            continue;
        for (j = 0; j < TS2_LOCK_SLOTS; j++)
            TS2_MEM32(player + TS2_LOCK_AT + TS2_LOCK_STEP * (uint32_t)j) = j == i ? held[j] : 0u;
        g_ts2_lock_mark = 1;
        g_esp -= 4;                         /* a return address for this run's ret */
        TS2_MEM32(g_esp) = 0;
        marks();
        g_ts2_lock_mark = 0;
        drawn++;
    }
    for (i = 0; i < TS2_LOCK_SLOTS; i++)
        TS2_MEM32(player + TS2_LOCK_AT + TS2_LOCK_STEP * (uint32_t)i) = held[i];
    /* The glow's middle is left set: the last piece is drawn when the next
     * site's piece is reserved, still as this marker's. A lamp's glow sets
     * its own (ts2_vr_glow_drawn). */
    if (drawn) {
        if (said++ < 4)
            fprintf(stderr, "[TS2-VR] the Homing Launcher's lock-on markers: %d drawn at their "
                    "targets in the world (the first at %.0f %.0f, %.1f deep)\n", drawn,
                    (double)g_ts2_lock_mid[0], (double)g_ts2_lock_mid[1], (double)g_ts2_lock_depth);
    }
    g_esp += 4;                             /* ret: this call's own return */
}

/* ---- Heat haze, VR's own ----
 *
 * The game's haze: every flame the flame drawer draws (USA sub_000B80E0:
 * fires, people burning, a hot barrel; its callers sub_000B8710) heats the
 * screen cells round where it projects -- sub_000CA7C0(camera, screen x y
 * z, z/w, strength), cells of 64x56 of 640x480 at 0x364358, faded from z/w
 * 0.9 to 1 -- and the camera's effects pass (sub_000CB930) bends the hot cells
 * from a copy of the screen (the grid, sub_000CA8F0). In VR a cell is some
 * 30 degrees of the view through the wide culling camera, the copy a
 * quarter of an eye's pixels and the bend whole console pixels: rectangles
 * of blocky smear.
 *
 * With HEAT HAZE on VR (xbox_vr_haze 1, the default in stereo) each call
 * still runs (the cells, and the game's random numbers it draws for far
 * flames, as ever), and also notes the flame as a hot spot in the world:
 * the point the flame drawer projected, which it still holds in esi at the
 * call (the particle's position, +0..+8, given to the projection
 * sub_000E6C80 at 0x000B8317), checked against the screen point it passed
 * through the camera's matrix. Spots within a merge distance are one,
 * hotter and wider. Where the game would draw its grid, the renderer draws
 * each spot's shimmer instead (xbox_D3D8DrawHaze) and the grid is left out;
 * HEAT HAZE GAME draws the grid as before, OFF neither. */
#define TS2_HAZE_MAX     32
#define TS2_HAZE_RADIUS  0.45f      /* units (metres): a spot's shimmer, before merging */
#define TS2_HAZE_MERGE   0.7f       /* units: spots nearer than this are one */
#define TS2_HAZE_NEAREST 1.5f       /* units: spots nearer the camera are close heat, not patches */
/* The game's own gun, in metres from the camera along its axes (x right, y
 * up, z forward): in front, from a little below the eye to the waist,
 * either side (two guns). Close heat there is the gun's. */
#define TS2_HAZE_GUN_NEAR  0.05f
#define TS2_HAZE_GUN_FAR   1.3f
#define TS2_HAZE_GUN_LOW  (-0.7f)
#define TS2_HAZE_GUN_HIGH  0.15f
#define TS2_HAZE_GUN_SIDE  0.65f
static XboxD3D8Haze g_ts2_haze[TS2_HAZE_MAX];
static int g_ts2_haze_n;
static unsigned long g_ts2_haze_seen, g_ts2_haze_off_screen, g_ts2_haze_near, g_ts2_haze_gun;
static float g_ts2_haze_nearest = 1e30f;    /* the nearest spot kept since the last report */
static float g_ts2_near_heat;               /* this frame's close heat (strengths summed) */

static void ts2_vr_heat(void (*heat)(void))
{
    uint32_t at = TS2_MEM32(g_esp + 8), pt = g_esi;
    uint32_t cam = k_ts2_vr.camera ? TS2_MEM32(k_ts2_vr.camera) : 0;
    uint32_t m = ts2_vr_ok(cam, 0x300) ? TS2_MEM32(cam + 0x20C) : 0;
    uint32_t vp = k_ts2_vr.viewport ? TS2_MEM32(k_ts2_vr.viewport) : 0;
    float zw = TS2_MEMF(g_esp + 12), strength = TS2_MEMF(g_esp + 16), sx = 0.0f, sy = 0.0f, p[3], fade, s;
    int ok = ts2_vr_ok(at, 8) && ts2_vr_ok(pt, 12) && ts2_vr_ok(m, 64) && ts2_vr_ok(vp, 0x28);
    int i, k;

    if (ok) {
        sx = TS2_MEMF(at);
        sy = TS2_MEMF(at + 4);
        for (k = 0; k < 3; k++)
            p[k] = TS2_MEMF(pt + 4u * (uint32_t)k);
    }
    heat();                             /* the game's own cells, as ever */
    if (ts2_vr_trace()) {
        static int said;
        if (said++ < 6)
            fprintf(stderr, "[TS2-VR] haze: heat at %.1f %.1f z/w %.4f strength %.3f, its point %.2f %.2f %.2f%s\n",
                    (double)sx, (double)sy, (double)zw, (double)strength, (double)(ok ? p[0] : 0.0f),
                    (double)(ok ? p[1] : 0.0f), (double)(ok ? p[2] : 0.0f), ok ? "" : " (not read)");
    }
    if (xbox_vr_haze() != 1 || !ok || !(strength > 0.0f) || ts2_cam_to_texture())
        return;
    {
        /* The point through the camera's matrix lands where the game said
         * (else it is not a point in the world: none). */
        float c[4], gx, gy;
        for (k = 0; k < 4; k++)
            c[k] = p[0] * TS2_MEMF(m + 4u * (uint32_t)k) + p[1] * TS2_MEMF(m + 0x10 + 4u * (uint32_t)k) +
                   p[2] * TS2_MEMF(m + 0x20 + 4u * (uint32_t)k) + TS2_MEMF(m + 0x30 + 4u * (uint32_t)k);
        if (!(c[3] > 1e-3f))
            return;
        gx = (float)(int32_t)TS2_MEM32(vp + 8) + (float)(int32_t)TS2_MEM32(vp + 0x10) * c[0] / c[3];
        gy = (float)(int32_t)TS2_MEM32(vp + 0x1C) - (float)(int32_t)TS2_MEM32(vp + 0x24) * c[1] / c[3];
        g_ts2_haze_seen++;
        if (fabsf(gx - sx) > 3.0f || fabsf(gy - sy) > 3.0f) {
            if (g_ts2_haze_off_screen++ < 8)
                fprintf(stderr, "[TS2-VR] haze: a hot spot not where its point projects (%.1f %.1f against "
                        "%.1f %.1f): left out\n", (double)sx, (double)sy, (double)gx, (double)gy);
            return;
        }
    }
    /* As the game fades its own: full nearer than z/w 0.9, none at 1. */
    fade = 1.0f - 10.0f * (zw - 0.9f);
    fade = fade > 1.0f ? 1.0f : fade < 0.0f ? 0.0f : fade;
    s = strength * fade * fade;
    if (!(s > 0.01f))
        return;
    {
        /* At the camera, not a patch in the world: as one, half a metre off,
         * it covered half the view, bent hard (the right side of Siberia's
         * tunnels flashing as the player fired, the ground shimmering at
         * the level's start). There it is either the game's own
         * first-person gun's heat -- its muzzle, in front and to the side
         * where the game holds its gun (TS2_HAZE_GUN_*); in VR the gun is
         * in the hand, so it is left out -- or the player's own fire (the
         * player on fire), which adds to the close heat (g_ts2_near_heat)
         * that the renderer turns into a shimmer round the view
         * (ts2_vr_haze_grid). */
        float c[3], dc;
        for (k = 0; k < 3; k++)
            c[k] = p[k] - TS2_MEMF(cam + 0x27C + 4u * (uint32_t)k);
        dc = sqrtf(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]);
        if (dc < TS2_HAZE_NEAREST * TS2_VR_UNITS_PER_METRE) {
            float r[3], u[3], f[3], cx, cy, cz, upm = TS2_VR_UNITS_PER_METRE;
            if (!ts2_cam_axes(cam, r, u, f))
                return;
            cx = (c[0] * r[0] + c[1] * r[1] + c[2] * r[2]) / upm;
            cy = (c[0] * u[0] + c[1] * u[1] + c[2] * u[2]) / upm;
            cz = (c[0] * f[0] + c[1] * f[1] + c[2] * f[2]) / upm;
            if (cz > TS2_HAZE_GUN_NEAR && cz < TS2_HAZE_GUN_FAR && cy > TS2_HAZE_GUN_LOW &&
                cy < TS2_HAZE_GUN_HIGH && fabsf(cx) < TS2_HAZE_GUN_SIDE) {
                g_ts2_haze_gun++;
                return;
            }
            g_ts2_near_heat += s;
            g_ts2_haze_near++;
            return;
        }
        if (dc < g_ts2_haze_nearest)
            g_ts2_haze_nearest = dc;
    }
    for (i = 0; i < g_ts2_haze_n; i++) {
        XboxD3D8Haze *h = &g_ts2_haze[i];
        float d[3], dd;
        for (k = 0; k < 3; k++)
            d[k] = p[k] - h->pos[k];
        dd = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (dd < TS2_HAZE_MERGE * TS2_VR_UNITS_PER_METRE) {
            /* One spot: the middle drawn towards the hotter, wide enough
             * for both, hotter. */
            float wgt = s / (s + h->strength);
            for (k = 0; k < 3; k++)
                h->pos[k] += d[k] * wgt;
            if (h->radius < (TS2_HAZE_RADIUS * TS2_VR_UNITS_PER_METRE + dd * 0.5f) && h->radius < 1.5f)
                h->radius = TS2_HAZE_RADIUS * TS2_VR_UNITS_PER_METRE + dd * 0.5f;
            h->strength = h->strength + s * 0.5f > 1.0f ? 1.0f : h->strength + s * 0.5f;
            return;
        }
    }
    if (g_ts2_haze_n >= TS2_HAZE_MAX)
        return;
    memset(&g_ts2_haze[g_ts2_haze_n], 0, sizeof g_ts2_haze[0]);
    for (k = 0; k < 3; k++)
        g_ts2_haze[g_ts2_haze_n].pos[k] = p[k];
    g_ts2_haze[g_ts2_haze_n].radius = TS2_HAZE_RADIUS * TS2_VR_UNITS_PER_METRE;
    g_ts2_haze[g_ts2_haze_n].strength = s > 1.0f ? 1.0f : s;
    g_ts2_haze_n++;
}

/* The camera's effects pass's haze grid (sub_000CA8F0): the game's, VR's own
 * (and the grid left out), or none. A view going into a texture keeps the
 * game's. */
static void ts2_vr_haze_grid(void (*grid)(void))
{
    int mode = xbox_vr_haze();

    if (ts2_vr_trace()) {
        static int said;
        if (!said++)
            fprintf(stderr, "[TS2-VR] haze: the grid's call reached (heat haze %s)%s\n",
                    mode == 1 ? "VR" : mode == 2 ? "game" : "off", ts2_cam_to_texture() ? ", a view into a texture" : "");
    }
    if (mode == 2 || ts2_cam_to_texture()) {
        g_ts2_haze_n = 0;
        g_ts2_near_heat = 0.0f;
        grid();
        return;
    }
    {
        /* The close heat (the player's own fire): a level that rises with
         * this frame's at once and falls by a 45th a frame (gone in 0.75 s),
         * so it neither flashes nor stutters as the flames come and go;
         * drawn as the renderer's shimmer round the view (a spot of radius
         * 0). RECOMP_TS2_VR_HAZE_NEAR_FAKE=<0..1> (research) holds the level
         * there without a fire. */
        static float level, fake_near = -1.0f;
        float target = g_ts2_near_heat * 0.5f;
        if (fake_near < 0.0f) {
            const char *v = getenv("RECOMP_TS2_VR_HAZE_NEAR_FAKE");
            fake_near = v && *v ? (float)atof(v) : 0.0f;
        }
        if (fake_near > target)
            target = fake_near;
        if (target > 1.0f)
            target = 1.0f;
        level = target > level ? target : (level > 1.0f / 45.0f ? level - 1.0f / 45.0f : 0.0f);
        g_ts2_near_heat = 0.0f;
        if (mode == 1 && level > 0.01f && g_ts2_haze_n < TS2_HAZE_MAX) {
            XboxD3D8Haze *h = &g_ts2_haze[g_ts2_haze_n++];
            memset(h, 0, sizeof *h);
            h->radius = 0.0f;
            h->strength = 0.8f * level;
        }
    }
    {
        /* RECOMP_TS2_VR_HAZE_FAKE=<metres> (research): a hot spot that far in
         * front of the camera and a little below, every frame, to see the
         * renderer's shimmer where no flame burns. */
        static float fake = -1.0f;
        if (fake < 0.0f) {
            const char *v = getenv("RECOMP_TS2_VR_HAZE_FAKE");
            fake = v && *v ? (float)atof(v) : 0.0f;
        }
        if (fake > 0.0f && mode == 1 && g_ts2_haze_n < TS2_HAZE_MAX) {
            uint32_t cam = k_ts2_vr.camera ? TS2_MEM32(k_ts2_vr.camera) : 0;
            float r[3], u[3], f[3];
            if (ts2_vr_ok(cam, 0x300) && ts2_cam_axes(cam, r, u, f)) {
                XboxD3D8Haze *h = &g_ts2_haze[g_ts2_haze_n++];
                int k;
                memset(h, 0, sizeof *h);
                for (k = 0; k < 3; k++)
                    h->pos[k] = TS2_MEMF(cam + 0x27C + 4u * (uint32_t)k) + f[k] * fake * TS2_VR_UNITS_PER_METRE -
                                u[k] * 0.4f * TS2_VR_UNITS_PER_METRE;
                h->radius = 0.6f * TS2_VR_UNITS_PER_METRE;
                h->strength = 1.0f;
            }
        }
    }
    if (mode == 1 && g_ts2_haze_n > 0) {
        uint32_t cam = k_ts2_vr.camera ? TS2_MEM32(k_ts2_vr.camera) : 0;
        uint32_t m = ts2_vr_ok(cam, 0x300) ? TS2_MEM32(cam + 0x20C) : 0;
        int drawn = 0;
        if (ts2_vr_ok(m, 64)) {
            float vpm[16];
            int k;
            for (k = 0; k < 16; k++)
                vpm[k] = TS2_MEMF(m + 4u * (uint32_t)k);
            drawn = xbox_D3D8DrawHaze(vpm, hle_d3d8_interp_constants() + 60 * 4, g_ts2_haze, g_ts2_haze_n);
        }
        if (!drawn) {
            /* The renderer could not (its shaders, or no depth to read):
             * the game's own grid, rather than no haze. */
            g_ts2_haze_n = 0;
            grid();
            return;
        }
        {
            /* Every 600 frames with haze (and the first): what was drawn. */
            static unsigned long frames;
            if (frames++ % 600 == 0) {
                fprintf(stderr, "[TS2-VR] haze: %d hot spot(s) this frame (first at %.2f %.2f %.2f, radius %.2f, "
                        "strength %.2f); nearest kept %.2f units away; %lu heat calls, %lu not at their points, "
                        "%lu close heat (round the view), %lu at the game's gun left out\n", g_ts2_haze_n,
                        (double)g_ts2_haze[0].pos[0], (double)g_ts2_haze[0].pos[1], (double)g_ts2_haze[0].pos[2],
                        (double)g_ts2_haze[0].radius, (double)g_ts2_haze[0].strength,
                        (double)(g_ts2_haze_nearest < 1e29f ? g_ts2_haze_nearest : 0.0f), g_ts2_haze_seen,
                        g_ts2_haze_off_screen, g_ts2_haze_near, g_ts2_haze_gun);
                g_ts2_haze_nearest = 1e30f;
            }
        }
    }
    g_ts2_haze_n = 0;
    g_esp += 4;                         /* the grid left out: its return */
}

/* ---- The game's small maths, run natively ----
 *
 * A CPU profile of a level with the VR camera forced on (PC; one on the
 * Quest agrees) had a tenth of the main thread in five
 * tiny maths routines: the 4x4 matrix multiply (USA sub_000E6AA0, 6%), a
 * point through a matrix to four components (sub_000E6C80) and to three in
 * place (sub_000E6BB0), the identity (sub_000E6470), and the CRT's float to
 * integer, _ftol2 (sub_001D2754). Lifted, every x87 operation goes through
 * the thread-local register file -- the stack array, its top, the control
 * word -- one load and store each, and on the Quest each thread-local
 * access is a call. Here each is the same arithmetic in locals: the same
 * operations in the same order, each product and sum rounded as the
 * precision-control bits round it (the lifter's RECOMP_FP_PC, its
 * recomp_fp_round24 copied below), the same float stores, the same
 * registers left behind; so the results are the lifted code's, bit for
 * bit. RECOMP_TS2_NATIVE_CHECK=1 runs both, keeps the lifted one's result
 * and counts every difference (the "[TS2] native maths" line);
 * RECOMP_TS2_NATIVE=0 runs the lifted ones alone. Attached per release in
 * config/<region>/overrides.inc (USA only for now). */
static int ts2_native_mode(void)        /* 0 lifted, 1 native, 2 both, compared */
{
    static int mode = -1;

    if (mode < 0) {
        const char *v = getenv("RECOMP_TS2_NATIVE_CHECK");
        mode = v && *v == '1' ? 2 : 1;
        v = getenv("RECOMP_TS2_NATIVE");
        if (v && *v == '0')
            mode = 0;
        if (mode != 1)
            fprintf(stderr, "[TS2] native maths: %s\n", mode ? "checked against the lifted code" : "off (lifted)");
    }
    return mode;
}

static unsigned long g_ts2_native_calls, g_ts2_native_diffs;

static void ts2_native_checked(const char *what, int differs)
{
    g_ts2_native_calls++;
    if (differs) {
        if (g_ts2_native_diffs++ < 12)
            fprintf(stderr, "[TS2] native maths: %s differs from the lifted code\n", what);
    }
    if ((g_ts2_native_calls & 0xFFFFFu) == 0)
        fprintf(stderr, "[TS2] native maths: %lu calls checked, %lu differed\n", g_ts2_native_calls,
                g_ts2_native_diffs);
}

/* recomp_fp_round24 (xboxrecomp templates/runtime/recomp_types.h): the
 * significand to 24 bits, the exponent kept at the register's range. */
static double ts2_round24(double x)
{
    double ax = fabs(x);
    int e;

    if ((ax <= 3.4028234663852886e38 && ax >= 1.1754943508222875e-38) || ax == 0.0 || x != x ||
        ax == INFINITY)
        return (double)(float)x;
    x = frexp(x, &e);
    return ldexp((double)(float)x, e);
}
#define TS2_PC(x) (pc24 ? ts2_round24(x) : (double)(x))

static int ts2_same_bits(const float *a, uint32_t at, int n)
{
    int k;

    /* A NaN either way is the same NaN: which operand's sign and payload
     * an operation keeps is up to the compiler's operand order, lifted or
     * not (seen with a camera matrix briefly holding NaNs), and nothing
     * the game compares can tell them apart. */
    for (k = 0; k < n; k++) {
        float g = TS2_MEMF(at + 4u * (uint32_t)k);
        if (memcmp(&g, &a[k], 4) != 0 && !(g != g && a[k] != a[k]))
            return 0;
    }
    return 1;
}

/* sub_000E6AA0(out, a, b): out = a b, rows. Each element summed from the
 * last term down, the last product added last; out may be a or b (the
 * game then works in a copy). Leaves eax = a + 0x48, ecx = b (0 after the
 * copy), edx past the rows written. */
static void ts2_native_m4_mul(void (*lifted)(void))
{
    int mode = ts2_native_mode(), pc24 = !(g_fp_control_word & 0x300u), i, j;
    uint32_t out = TS2_MEM32(g_esp + 4), a = TS2_MEM32(g_esp + 8), b = TS2_MEM32(g_esp + 12);
    float A[16], B[16], R[16];

    if (!mode) {
        lifted();
        return;
    }
    for (i = 0; i < 16; i++) {
        A[i] = TS2_MEMF(a + 4u * (uint32_t)i);
        B[i] = TS2_MEMF(b + 4u * (uint32_t)i);
    }
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++) {
            double t = TS2_PC((double)B[12 + j] * (double)A[4 * i + 3]);
            t = TS2_PC(t + TS2_PC((double)B[8 + j] * (double)A[4 * i + 2]));
            t = TS2_PC(t + TS2_PC((double)B[4 + j] * (double)A[4 * i + 1]));
            t = TS2_PC(t + TS2_PC((double)A[4 * i] * (double)B[j]));
            R[4 * i + j] = (float)t;
        }
    if (mode == 2) {
        lifted();
        ts2_native_checked("the matrix multiply", !ts2_same_bits(R, out, 16));
        return;
    }
    for (i = 0; i < 16; i++)
        TS2_MEMF(out + 4u * (uint32_t)i) = R[i];
    g_eax = a + 0x48u;
    if (out == a || out == b) {
        g_ecx = 0;
        g_edx = g_esp - 0x40u - 0xCu + 0xCu + 0x48u;   /* the copy's rows (no caller reads it) */
    } else {
        g_ecx = b;
        g_edx = out + 0x48u;
    }
    g_esp += 4;
}

/* sub_000E6C80(m, v, out): out[0..3] = (v.x, v.y, v.z, 1) m, each
 * ((z m2j + y m1j) + x m0j) + m3j. v is read whole before out is written.
 * Leaves eax = m, ecx = out. */
static void ts2_native_point4(void (*lifted)(void))
{
    int mode = ts2_native_mode(), pc24 = !(g_fp_control_word & 0x300u), j;
    uint32_t m = TS2_MEM32(g_esp + 4), v = TS2_MEM32(g_esp + 8), out = TS2_MEM32(g_esp + 12);
    double x, y, z;
    float M[16], R[4];

    if (!mode) {
        lifted();
        return;
    }
    x = TS2_MEMF(v);
    y = TS2_MEMF(v + 4);
    z = TS2_MEMF(v + 8);
    for (j = 0; j < 16; j++)
        M[j] = TS2_MEMF(m + 4u * (uint32_t)j);
    for (j = 0; j < 4; j++) {
        double t = TS2_PC(z * (double)M[8 + j]);
        t = TS2_PC(t + TS2_PC(y * (double)M[4 + j]));
        t = TS2_PC(t + TS2_PC(x * (double)M[j]));
        t = TS2_PC(t + (double)M[12 + j]);
        R[j] = (float)t;
    }
    if (mode == 2) {
        int same;
        lifted();
        same = ts2_same_bits(R, out, 4);
        if (!same && g_ts2_native_diffs < 12)
            fprintf(stderr, "[TS2] native maths: point4 m %08X v %08X out %08X pc24 %d cw %04X: "
                    "native %.9g %.9g %.9g %.9g, lifted %.9g %.9g %.9g %.9g, v %.9g %.9g %.9g\n",
                    m, v, out, pc24, (unsigned)g_fp_control_word, (double)R[0], (double)R[1], (double)R[2],
                    (double)R[3], (double)TS2_MEMF(out), (double)TS2_MEMF(out + 4), (double)TS2_MEMF(out + 8),
                    (double)TS2_MEMF(out + 12), x, y, z);
        ts2_native_checked("a point through a matrix (4)", !same);
        return;
    }
    for (j = 0; j < 4; j++)
        TS2_MEMF(out + 4u * (uint32_t)j) = R[j];
    g_eax = m;
    g_ecx = out;
    g_esp += 4;
}

/* sub_000E6BB0(m, v): v = (v, 1) m in place, three components:
 * x' = ((m20 z + m10 y) + m00 x) + m30, y' = ((m01 x + m21 z) + m11 y) + m31,
 * z' = ((m02 x + m22 z) + m12 y) + m32. Leaves eax = v, ecx = z' as bits. */
static void ts2_native_point3(void (*lifted)(void))
{
    int mode = ts2_native_mode(), pc24 = !(g_fp_control_word & 0x300u), j;
    uint32_t m = TS2_MEM32(g_esp + 4), v = TS2_MEM32(g_esp + 8), zbits;
    double x, y, z, t;
    float M[16], R[3];

    if (!mode) {
        lifted();
        return;
    }
    x = TS2_MEMF(v);
    y = TS2_MEMF(v + 4);
    z = TS2_MEMF(v + 8);
    for (j = 0; j < 16; j++)
        M[j] = TS2_MEMF(m + 4u * (uint32_t)j);
    t = TS2_PC(TS2_PC((double)M[8] * z) + TS2_PC((double)M[4] * y));
    t = TS2_PC(t + TS2_PC((double)M[0] * x));
    R[0] = (float)TS2_PC(t + (double)M[12]);
    t = TS2_PC(TS2_PC((double)M[1] * x) + TS2_PC((double)M[9] * z));
    t = TS2_PC(t + TS2_PC((double)M[5] * y));
    R[1] = (float)TS2_PC(t + (double)M[13]);
    t = TS2_PC(TS2_PC((double)M[2] * x) + TS2_PC((double)M[10] * z));
    t = TS2_PC(t + TS2_PC((double)M[6] * y));
    R[2] = (float)TS2_PC(t + (double)M[14]);
    if (mode == 2) {
        lifted();
        ts2_native_checked("a point through a matrix (3)", !ts2_same_bits(R, v, 3));
        return;
    }
    for (j = 0; j < 3; j++)
        TS2_MEMF(v + 4u * (uint32_t)j) = R[j];
    memcpy(&zbits, &R[2], 4);
    g_eax = v;
    g_ecx = zbits;
    g_esp += 4;
}

/* sub_000E6470(m): the identity. Leaves eax = 4, ecx = 12, edx = m. */
static void ts2_native_identity(void (*lifted)(void))
{
    int mode = ts2_native_mode(), k;
    uint32_t m = TS2_MEM32(g_esp + 4);
    float R[16];

    if (!mode) {
        lifted();
        return;
    }
    for (k = 0; k < 16; k++)
        R[k] = (k % 5) == 0 ? 1.0f : 0.0f;
    if (mode == 2) {
        lifted();
        ts2_native_checked("the identity", !ts2_same_bits(R, m, 16));
        return;
    }
    for (k = 0; k < 16; k++)
        TS2_MEMF(m + 4u * (uint32_t)k) = R[k];
    g_eax = 4;
    g_ecx = 12;
    g_edx = m;
    g_esp += 4;
}

/* recomp_frndint and recomp_fist (recomp_types.h), 64 bits: an integer store
 * by the control word's rounding, integer-indefinite when out of range. */
static int64_t ts2_fist64(double value, uint16_t control)
{
    double r;

    if (isfinite(value)) {
        switch ((control >> 10) & 3) {
        case 1: r = floor(value); break;
        case 2: r = ceil(value); break;
        case 3: r = trunc(value); break;
        default: {
            double lo = floor(value), fraction = value - lo;
            r = lo;
            if (fraction > 0.5 || (fraction == 0.5 && fmod(lo, 2.0) != 0.0))
                r = lo + 1.0;
            break;
        }
        }
    } else {
        r = value;
    }
    if (!isfinite(r) || r < -9223372036854775808.0 || r >= 9223372036854775808.0)
        return INT64_MIN;
    return (int64_t)r;
}

/* sub_001D2754, _ftol2: st0 to edx:eax toward zero, st0 popped. Stored
 * rounded (fistp), then put right by the sign of what the rounding took
 * away, as a float: up one for a negative value rounded down, down one
 * for a positive rounded up. The sign looked at is float(st0)'s, or the
 * high word's when the low word is zero; both zero is 0 (or the
 * integer-indefinite) as stored. Leaves ecx as the correction leaves it. */
static void ts2_native_ftol(void (*lifted)(void))
{
    int mode = ts2_native_mode(), pc24 = !(g_fp_control_word & 0x300u);
    double v;
    int64_t r;
    uint32_t lo, hi, ra, rd, rc = g_ecx;

    if (!mode) {
        lifted();
        return;
    }
    v = g_fp_stack[g_fp_top & 7u];
    r = ts2_fist64(v, g_fp_control_word);
    lo = (uint32_t)(uint64_t)r;
    hi = (uint32_t)((uint64_t)r >> 32);
    ra = lo;
    rd = hi;
    if (lo != 0 || (hi & 0x7FFFFFFFu) != 0) {
        float vf = (float)v, df = (float)TS2_PC(v - (double)r);
        uint32_t sign, bits;
        int cf;

        memcpy(&bits, &df, 4);
        if (lo != 0)
            memcpy(&sign, &vf, 4);
        else
            sign = hi;
        if (sign & 0x80000000u) {
            uint32_t c = bits ^ 0x80000000u;
            uint64_t s;
            cf = (uint64_t)c + 0x7FFFFFFFu > 0xFFFFFFFFu;
            rc = c + 0x7FFFFFFFu;
            s = (uint64_t)lo + (uint64_t)cf;
            ra = (uint32_t)s;
            rd = hi + (uint32_t)(s >> 32);
        } else {
            cf = (uint64_t)bits + 0x7FFFFFFFu > 0xFFFFFFFFu;
            rc = bits + 0x7FFFFFFFu;
            ra = lo - (uint32_t)cf;
            rd = hi - (uint32_t)(lo < (uint32_t)cf);
        }
    }
    if (mode == 2) {
        lifted();
        ts2_native_checked("_ftol2", g_eax != ra || g_edx != rd || g_ecx != rc);
        return;
    }
    g_fp_top = (g_fp_top + 1u) & 7u;
    g_eax = ra;
    g_edx = rd;
    g_ecx = rc;
    g_esp += 4;
}
#undef TS2_PC

/* ---- Rooms seen through doorways ----
 *
 * The level's rooms are drawn when the room-to-room pass (sub_0001F450 in
 * USA, through a pointer) finds them through the doorways from the
 * camera's room: each doorway is projected with the camera and clipped to
 * the rectangle it is seen through, and each room keeps a rectangle in
 * whole screen pixels (camera+0x35C + 12 * room: left, top, right, bottom,
 * 16 bits; reset empty every frame). The scene draws a room only if its
 * rectangle is wider and taller than nothing (sub_0001DA30, 0x0001DDE0).
 * In VR the camera is widened (ts2_camera_setup) and everything projects
 * many times smaller, so a far doorway rounded to no pixels at all and the
 * rooms behind it were not drawn: sky until you came closer.
 *
 * So in VR the pass runs on a viewport (the record at [vp]: left +0, right
 * +4, centre x +8, half width +0x10, top +0x14, bottom +0x18, centre y
 * +0x1C, half height +0x24, whole pixels) TS2_VR_PORTAL_K times larger,
 * which leaves its clipping (done in -1..1) as it was and its rounding that
 * many times finer, and each room found is given back in the screen's
 * pixels, rounded outwards: a room seen at all keeps at least a pixel.
 * RECOMP_TS2_VR_PORTALS=0 leaves the pass alone. */
#define TS2_VR_PORTAL_K 8
static long g_ts2_rooms_seen, g_ts2_rooms_saved;   /* RECOMP_TS2_VR_TRACE: counted */

/* ... and from where the head is. The eyes are drawn about the game's
 * camera from the head as it stands in the room (xbox_vr_head_point): a
 * step, a lean or a turn of the body since the last recentre moves them,
 * and the game's camera -- the player's eye -- does not move with it. The
 * pass found the rooms seen from the camera, and a doorway lined up from
 * there is not lined up from a head a metre away: the rooms behind it were
 * sky until the player walked near (in every level; the Quest's
 * logs had recentres metres apart, so heads that far from the camera are
 * ordinary). A PC run with the camera forced wide and every room the walk
 * reached drawn showed the pass itself hides nothing a camera sees.
 *
 * So for the pass alone the camera is put at the head: its position
 * (+0x27C, for the doorways' sides), its matrix ([+0x20C], world to clip,
 * rows: the translation row moved), and its room (+0x294, else +0x298:
 * where the walk starts), stepped from the camera's to the head's by the
 * game's own room step (k_ts2_vr_room_step), as camera_update moves its
 * camera. All three are put back after. The head's offset is taken along
 * the camera's own axes: forward +0x2E4 (the player's +0x108), right and
 * up square to it about the world's y. RECOMP_TS2_VR_HEAD_TEST=x,y,z
 * (research): a head that many metres off (right, up, forward) without a
 * headset, so a PC run culls from somewhere it does not draw from. */
extern void (*const k_ts2_vr_room_step)(void);
typedef struct { uint32_t m, room_at, room; float pos[3], row[4], d[3]; } Ts2HeadPass;

static int ts2_vr_head_test(float out[3])
{
    static int have = -1;
    static float t[3];

    if (have < 0) {
        const char *v = getenv("RECOMP_TS2_VR_HEAD_TEST");
        have = v && sscanf(v, "%f,%f,%f", &t[0], &t[1], &t[2]) == 3;
    }
    if (have) {
        out[0] = t[0] * TS2_VR_UNITS_PER_METRE;
        out[1] = t[1] * TS2_VR_UNITS_PER_METRE;
        out[2] = t[2] * TS2_VR_UNITS_PER_METRE;
    }
    return have;
}

static int ts2_cam_axes(uint32_t cam, float r[3], float u[3], float f[3])
{
    float len, lr;
    int k;

    for (k = 0; k < 3; k++)
        f[k] = TS2_MEMF(cam + 0x2E4 + 4u * (uint32_t)k);
    len = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
    lr = sqrtf(f[0] * f[0] + f[2] * f[2]);
    if (!(len > 1e-4f) || !(lr > 1e-4f * len))
        return 0;                           /* no forward, or straight up or down */
    for (k = 0; k < 3; k++)
        f[k] /= len;
    r[0] = -f[2] / (lr / len); r[1] = 0.0f; r[2] = f[0] / (lr / len);
    u[0] = r[1] * f[2] - r[2] * f[1];
    u[1] = r[2] * f[0] - r[0] * f[2];
    u[2] = r[0] * f[1] - r[1] * f[0];
    return 1;
}

static int ts2_vr_pass_from_head(uint32_t cam, Ts2HeadPass *h)
{
    float hd[3], f[3], r[3], u[3], d[3], len;
    uint32_t m = TS2_MEM32(cam + 0x20C);
    int k, j;

    if (!k_ts2_vr_room_step || !ts2_vr_ok(m, 0x40))
        return 0;
    if (!xbox_vr_head_point(hd) && !ts2_vr_head_test(hd))
        return 0;
    if (!ts2_cam_axes(cam, r, u, f))
        return 0;
    for (k = 0; k < 3; k++)
        d[k] = hd[0] * r[k] + hd[1] * u[k] + hd[2] * f[k];
    len = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    if (!(len > 0.01f * TS2_VR_UNITS_PER_METRE))
        return 0;                           /* at the camera: nothing to move */
    if (len > 4.0f * TS2_VR_UNITS_PER_METRE)
        for (k = 0; k < 3; k++)
            d[k] *= 4.0f * TS2_VR_UNITS_PER_METRE / len;
    h->m = m;
    h->room_at = TS2_MEM32(cam + 0x294) ? cam + 0x294 : cam + 0x298;
    h->room = TS2_MEM32(h->room_at);
    for (k = 0; k < 3; k++) {
        h->pos[k] = TS2_MEMF(cam + 0x27C + 4u * (uint32_t)k);
        h->d[k] = d[k];
    }
    for (j = 0; j < 4; j++)
        h->row[j] = TS2_MEMF(m + 0x30 + 4u * (uint32_t)j);
    if (h->room) {
        uint32_t at, args[4], room;
        g_esp -= 0x20;
        at = g_esp;
        for (k = 0; k < 3; k++) {
            TS2_MEMF(at + 4u * (uint32_t)k) = h->pos[k];
            TS2_MEMF(at + 0x10 + 4u * (uint32_t)k) = d[k];
        }
        args[0] = at; args[1] = h->room; args[2] = at + 0x10; args[3] = 0;
        room = ts2_call(k_ts2_vr_room_step, 4, args);
        g_esp += 0x20;
        if (room)
            TS2_MEM32(h->room_at) = room;
    }
    for (k = 0; k < 3; k++)
        TS2_MEMF(cam + 0x27C + 4u * (uint32_t)k) = h->pos[k] + d[k];
    for (j = 0; j < 4; j++)
        TS2_MEMF(m + 0x30 + 4u * (uint32_t)j) = h->row[j] -
            (d[0] * TS2_MEMF(m + 4u * (uint32_t)j) + d[1] * TS2_MEMF(m + 0x10 + 4u * (uint32_t)j) +
             d[2] * TS2_MEMF(m + 0x20 + 4u * (uint32_t)j));
    if (ts2_vr_trace()) {
        static int frames;
        if (frames++ % 600 == 0) {
            /* The axes checked against the matrix: ahead of the camera is
             * the middle of the view, right of it right, up up. */
            float pt[3][3], c[4];
            int a;
            for (k = 0; k < 3; k++) {
                pt[0][k] = h->pos[k] + 10.0f * f[k];
                pt[1][k] = pt[0][k] + r[k];
                pt[2][k] = pt[0][k] + u[k];
            }
            fprintf(stderr, "[TS2-VR] rooms from the head: %.2f %.2f %.2f units off the camera (head %.2f %.2f %.2f), "
                    "room %u -> %u; at the camera, 10 ahead / +right / +up land at",
                    (double)d[0], (double)d[1], (double)d[2], (double)hd[0], (double)hd[1], (double)hd[2],
                    h->room, TS2_MEM32(h->room_at));
            for (a = 0; a < 3; a++) {
                for (j = 0; j < 4; j++)
                    c[j] = pt[a][0] * TS2_MEMF(m + 4u * (uint32_t)j) + pt[a][1] * TS2_MEMF(m + 0x10 + 4u * (uint32_t)j) +
                           pt[a][2] * TS2_MEMF(m + 0x20 + 4u * (uint32_t)j) + h->row[j];
                fprintf(stderr, " (%.2f %.2f)", c[3] != 0.0f ? (double)(c[0] / c[3]) : 0.0,
                        c[3] != 0.0f ? (double)(c[1] / c[3]) : 0.0);
            }
            fprintf(stderr, "\n");
        }
    }
    return 1;
}

static void ts2_vr_pass_back(uint32_t cam, const Ts2HeadPass *h)
{
    int k;

    for (k = 0; k < 3; k++)
        TS2_MEMF(cam + 0x27C + 4u * (uint32_t)k) = h->pos[k];
    for (k = 0; k < 4; k++)
        TS2_MEMF(h->m + 0x30 + 4u * (uint32_t)k) = h->row[k];
    TS2_MEM32(h->room_at) = h->room;
}

/* The room pass as a VR-menu screenshot was taken (rooms were still shown
 * as sky, only where rooms join indoors): where the camera and the head
 * were, the room the walk started in, and every room it reached -- its
 * depth (doorways from the start) and the part of the screen it is seen
 * through, "none" for one reached but not seen, which the scene then
 * leaves out. RECOMP_TS2_VR_ROOMS_LOG=n (research): the same every n
 * passes without a headset. */
static void ts2_vr_rooms_log(uint32_t cam, int rooms, const Ts2HeadPass *hp)
{
    static unsigned shots_seen;
    static int every = -1;
    static unsigned long passes;
    unsigned shots = xbox_vr_shots_taken();
    char line[200];
    int r, n = 0, len = 0, seen = 0, reached = 0;

    if (every < 0) {
        const char *v = getenv("RECOMP_TS2_VR_ROOMS_LOG");
        every = v && atoi(v) > 0 ? atoi(v) : 0;
    }
    passes++;
    if (shots == shots_seen && !(every && passes % (unsigned long)every == 0))
        return;
    shots_seen = shots;
    fprintf(stderr, "[TS2-VR] rooms at screenshot %u: camera %.2f %.2f %.2f, room %u (%u before)",
            shots, (double)TS2_MEMF(cam + 0x27C), (double)TS2_MEMF(cam + 0x280), (double)TS2_MEMF(cam + 0x284),
            TS2_MEM32(cam + 0x294), TS2_MEM32(cam + 0x298));
    if (hp)
        fprintf(stderr, "; the pass from the head, %.2f %.2f %.2f off, its room %u", (double)hp->d[0],
                (double)hp->d[1], (double)hp->d[2], hp->room);
    fprintf(stderr, "; deepest %d\n", (int)TS2_MEM32(cam + 0xCC4));
    for (r = 1; r <= rooms; r++) {
        uint32_t at = cam + 0x358u + 12u * (uint32_t)r;
        int depth = (int)TS2_MEM32(at);
        int x0 = TS2_MEM16(at + 4), y0 = TS2_MEM16(at + 6), x1 = TS2_MEM16(at + 8), y1 = TS2_MEM16(at + 10);
        int k;

        if (depth < 0)
            continue;
        reached++;
        if (x1 > x0 && y1 > y0) {
            seen++;
            k = snprintf(line + len, sizeof line - (size_t)len, " %d:%d:%d,%d-%d,%d", r, depth, x0, y0, x1, y1);
        } else {
            k = snprintf(line + len, sizeof line - (size_t)len, " %d:%d:none", r, depth);
        }
        if (k > 0 && len + k < (int)sizeof line - 1)
            len += k;
        if (++n % 6 == 0 || len > 150) {
            fprintf(stderr, "[TS2-VR]   rooms (room:depth:screen)%s\n", line);
            len = 0;
        }
    }
    if (len)
        fprintf(stderr, "[TS2-VR]   rooms (room:depth:screen)%s\n", line);
    fprintf(stderr, "[TS2-VR]   %d rooms reached, %d seen\n", reached, seen);
}

static void ts2_vr_portals(void (*portals)(void), uint32_t vp_at, uint32_t rooms_at)
{
    static const uint32_t fields[8] = { 0x00, 0x04, 0x08, 0x10, 0x14, 0x18, 0x1C, 0x24 };
    static int on = -1, force = -1;
    uint32_t vp = TS2_MEM32(vp_at), cam = k_ts2_vr.camera ? TS2_MEM32(k_ts2_vr.camera) : 0;
    int32_t keep[8];
    int i, r, rooms, moved = 0;
    Ts2HeadPass hp;

    g_ts2_portal_calls[g_ts2_draw_only ? 1 : 0]++;
    if (on < 0) {
        const char *v = getenv("RECOMP_TS2_VR_PORTALS");
        on = !(v && *v == '0');
        v = getenv("RECOMP_TS2_VR_FORCE_CULL");
        force = v && *v && strcmp(v, "0") != 0;
    }
    if (ts2_vr_trace()) {
        static int said;
        if (!said++)
            fprintf(stderr, "[TS2-VR] room pass: on %d, stereo %d, forced %d, viewport %08X, camera %08X\n",
                    on, ts2_vr_stereo_now(), force, vp, cam);
    }
    /* A camera whose view goes into a texture is not widened
     * (ts2_camera_setup): its rooms as the console finds them. */
    if (!on || !(ts2_vr_stereo_now() || force) || !ts2_vr_ok(vp, 0x28) || !ts2_vr_ok(cam, 0xF84) ||
        ts2_cam_to_texture()) {
        portals();
        return;
    }
    for (i = 0; i < 8; i++) {
        keep[i] = (int32_t)TS2_MEM32(vp + fields[i]);
        TS2_MEM32(vp + fields[i]) = (uint32_t)(keep[i] * TS2_VR_PORTAL_K);
    }
    {
        static int head = -1;

        if (head < 0)
            head = recomp_config_bool("RECOMP_TS2_VR_ROOMS_FROM_HEAD", "ts2_vr_rooms_from_head", 1);
        moved = head && ts2_vr_pass_from_head(cam, &hp);
        portals();
        if (moved)
            ts2_vr_pass_back(cam, &hp);
    }
    for (i = 0; i < 8; i++)
        TS2_MEM32(vp + fields[i]) = (uint32_t)keep[i];
    if (ts2_vr_trace()) {
        static int frames;
        if (++frames % 600 == 0) {
            fprintf(stderr, "[TS2-VR] rooms seen a frame, last 600: %.2f, of which %.2f under a pixel "
                    "at the screen's own pixels (kept by the finer pass)\n",
                    g_ts2_rooms_seen / 600.0, g_ts2_rooms_saved / 600.0);
            g_ts2_rooms_seen = g_ts2_rooms_saved = 0;
        }
    }
    rooms = (int)TS2_MEM32(rooms_at);
    if (rooms > 200)
        rooms = 200;
    {
        /* RECOMP_TS2_VR_ROOMS_ALL=1 (research): every room the walk reached
         * (a depth, through doorways facing the camera) given the whole
         * screen, so a frame compared with one culled as usual shows what
         * the doorway test hid that could be seen. */
        static int all = -1;
        if (all < 0) {
            const char *v = getenv("RECOMP_TS2_VR_ROOMS_ALL");
            all = v && *v == '1';
        }
        if (all) {
            for (r = 1; r <= rooms; r++) {
                uint32_t at = cam + 0x358u + 12u * (uint32_t)r;
                if ((int32_t)TS2_MEM32(at) < 0)
                    continue;
                TS2_MEM16(at + 4) = (uint16_t)keep[0];
                TS2_MEM16(at + 6) = (uint16_t)keep[4];
                TS2_MEM16(at + 8) = (uint16_t)keep[1];
                TS2_MEM16(at + 10) = (uint16_t)keep[5];
            }
            return;
        }
    }
    /* Rooms are 1 to [rooms] (the game's own loops, sub_0001E8B0 and the
     * pass's bucketing, start at 1): "room 0"'s record, camera+0x358, is
     * the camera's own fields. These loops once began at 0 and could
     * divide those by eight whenever they looked like a rectangle. */
    for (r = 1; r <= rooms; r++) {
        uint32_t at = cam + 0x35Cu + 12u * (uint32_t)r;
        int x0 = TS2_MEM16(at), y0 = TS2_MEM16(at + 2), x1 = TS2_MEM16(at + 4), y1 = TS2_MEM16(at + 6);
        int k = TS2_VR_PORTAL_K;

        if (x1 <= x0 || y1 <= y0)
            continue;                       /* not seen this frame */
        g_ts2_rooms_seen++;
        if (x1 - x0 < k || y1 - y0 < k)
            g_ts2_rooms_saved++;            /* under a pixel: the screen's own pixels lost it */
        x0 = x0 >= 0 ? x0 / k : -((-x0 + k - 1) / k);
        y0 = y0 >= 0 ? y0 / k : -((-y0 + k - 1) / k);
        x1 = x1 >= 0 ? (x1 + k - 1) / k : -((-x1) / k);
        y1 = y1 >= 0 ? (y1 + k - 1) / k : -((-y1) / k);
        if (x1 <= x0) x1 = x0 + 1;
        if (y1 <= y0) y1 = y0 + 1;
        TS2_MEM16(at) = (int16_t)x0;
        TS2_MEM16(at + 2) = (int16_t)y0;
        TS2_MEM16(at + 4) = (int16_t)x1;
        TS2_MEM16(at + 6) = (int16_t)y1;
    }
    ts2_vr_rooms_log(cam, rooms, moved ? &hp : NULL);
}

/* The game's aim mode (its action 4, R3; sub_00140B00 USA, called by the
 * player update): on, it narrows the camera (a zoom by weapon) and draws
 * its aim reticle (draw_crosshair sub_000C83B0, site 0x000C87EC) while
 * player+0x884 is set. VR aims with the hand and R3 is bound to nothing,
 * but a lone stick click can still reach the game while a camera view is
 * on the virtual screen (an uneven both-sticks click for the VR menu, or
 * the stick pressed while panning), the game takes it there even unarmed
 * (state 8), and it stayed on after the view: the reticle on the HUD. So
 * for player 1 out of a camera view the aim mode is turned off after the
 * toggle, as the game itself turns it off (USA 0x00140C8E:
 * the camera's zoom target back to 60) -- before the update writes +0x884
 * from it the same frame. In a camera view R3 still zooms the camera. */
static void ts2_vr_aim_mode(void (*aim_toggle)(void))
{
    uint32_t player = ts2_vr_current();
    int off = (xbox_vr_enabled() || ts2_vr_reticle_test()) && player && player == ts2_vr_player() &&
              ts2_vr_ok(player, 0x160) && TS2_MEM32(player + TS2P_STATE) != 8;

    if (off)
        TS2_MEM32(player + 0xC) &= ~0x10u;  /* aim kept while unarmed: nothing brings it back */
    aim_toggle();
    if (off && (TS2_MEM32(player + 0xC) & 2u)) {
        uint32_t cam = k_ts2_vr.camera ? TS2_MEM32(k_ts2_vr.camera) : 0;
        if (ts2_vr_ok(cam, 0x334)) {
            TS2_MEM32(cam + 0x32C) = TS2_MEM32(cam + 0x328);
            TS2_MEM32(cam + 0x324) = TS2_MEM32(cam + 0x328);
            TS2_MEMF(cam + 0x328) = 60.0f;
        }
        TS2_MEM32(player + 0xC) &= ~6u;     /* aim, and zoomed */
        fprintf(stderr, "[TS2-VR] the game's aim mode turned off (state %u): VR aims with the hand\n",
                TS2_MEM32(player + TS2P_STATE));
    }
}

/* The boss's health bar, which did not show in VR (the helicopter's, fought
 * from a mounted gun). The in-level HUD draws it for the boss
 * at player+0x924 (Story only; the helicopter, type 0x1C9, sets itself
 * there when the fight starts, not on Easy) through sub_000C8F00 (the
 * name, a panel and 20 segments, top right) and, for the helicopter, a
 * second box sub_000C5AC0. Its pieces are placed nowhere, so in stereo
 * they reached the HUD plane only by "Other 2D", which a draw with a copy
 * of the whole screen still bound on any of its stages does not take --
 * as the mounted gun's magnified picture may leave it -- and such a draw
 * lay flat at each eye's corner. Drawn here under the HUD plane's own
 * placement (as the wrist's and the ammo's hooks place theirs): where the
 * rest of the HUD is, whatever is bound. Logged the first time. */
static void ts2_vr_hud_boss(void (*draw)(void), void (*batch_flush)(void))
{
    static int said;

    if (g_ts2_gun_hud || !ts2_vr_stereo_now()) {
        draw();
        return;
    }
    if (!said) {
        uint32_t player = ts2_vr_player(), boss = player ? TS2_MEM32(player + 0x924) : 0;
        said = 1;
        fprintf(stderr, "[TS2-VR] the boss's bar drawn on the HUD plane: boss %08X type %03X, health "
                "%.0f of %.0f (state %u)\n", boss, ts2_vr_ok(boss, 0x1A4) ? TS2_MEM32(boss + 8) : 0u,
                ts2_vr_ok(boss, 0x1A4) ? (double)TS2_MEMF(boss + 0x19C) : 0.0,
                ts2_vr_ok(boss, 0x1A4) ? (double)TS2_MEMF(boss + 0x1A0) : 0.0,
                player ? TS2_MEM32(player + TS2P_STATE) : 0u);
    }
    ts2_ui_flush(batch_flush);
    ts2_ui_flush(batch_flush);
    g_ts2_gun_hud = TS2_UI_CENTRE;
    draw();
    ts2_ui_flush(batch_flush);
    ts2_ui_flush(batch_flush);
    g_ts2_gun_hud = 0;
}

/* The game's flat sights while zoomed (USA sub_000C2CB0: the frame, the
 * range marks, the red dot; and sub_000C2A20, the scoped rifle's mode-5
 * sight, called at 0x000C8C7D), their arguments the caller's to clear: not
 * drawn while the scope's lens shows the zoom. */
static void ts2_vr_scope_overlay(void (*overlay)(void))
{
    if (xbox_vr_active()) {
        g_esp += 4;                         /* ret */
        return;
    }
    overlay();
}

/* The SBP90 Machinegun's rear screen (USA sub_000AD750: the gun model's
 * draw callback 9, which sub_000B2340 registers at 0x000B246C for weapon
 * 24, with a 32x32 texture of its own at [0x4AD670 + player * 4]). While
 * the gun is drawn it paints a 32x32 picture -- a dark ground, static
 * (HUD graphic 0x88), five bars, and the aim marks (0x16, the SBP90's own
 * crosshair) placed by the aim -- into the top-left corner of the screen
 * itself, and copies that corner into the texture (CopyRects,
 * sub_001B7CA0), which the model shows on its screen. On a television the
 * corner is under the overscan. In VR those 2D draws went onto the HUD,
 * where nothing draws over them: the marks, in black and white, beside the
 * place (1st, 2nd) at the HUD's top left, only with this gun (seen in
 * MapMaker). Left out in VR: the scope's lens sits over the gun's screen
 * whenever the gun is held (ts2_vr_scope, the SBP90's SQUARE sight), and
 * kept where the game draws it (the screen's inset, as Siberia's steam
 * window is) the corner would be in each eye's picture and in the scope's,
 * whose view is drawn into its layer's top left. The gun's screen keeps the
 * texture as it was made. */
static void ts2_vr_sbp90_screen(void (*screen)(void))
{
    if (xbox_vr_active()) {
        static int said;
        if (!said++)
            fprintf(stderr, "[TS2-VR] the SBP90's rear screen (drawn into the screen's corner and "
                    "copied onto the gun) left out in VR: the scope's lens is over it\n");
        g_esp += 4;                         /* ret */
        return;
    }
    screen();
}

/* Props' screens that show an animation (the computer screens of Space
 * Station and NeoTokyo, the Temporal Uplink's targeting picture): the draw
 * callbacks each release's overrides.inc names. Like the SBP90's, each
 * paints a small picture with 2D draws into the screen's top-left corner and
 * copies that corner into the prop's texture (CopyRects, sub_001B7CA0); on a
 * television the corner is under the overscan. In VR those 2D draws, placed
 * by no call site, went onto the HUD's plane at its top left, so the
 * animation floated in front of the player and the copy took an empty
 * corner. Now each callback is the screen's inset (xbox_D3D8SetScreenInset,
 * as camera_draw's remote views are): its draws are kept where the game
 * draws them, the same in both eyes, so the copy reads the picture, and
 * each piece keeps its own pixels (g_ts2_ui_corner), not widescreen's
 * placement, which would move it out of the corner. What stays in the eyes'
 * corner is a few dozen of the game's pixels at the outside of the view.
 * Single pass only, as camera_draw's: the two-pass replay does not record
 * the inset. The inset is set off VR too: there it changes nothing drawn,
 * and it tells the toolkit to keep the screen copies made inside it at the
 * frame's resolution (the handheld's map copies the whole screen and
 * shrinks the map from that copy), so the map is sharp on a PC drawing
 * larger than the console too. */
static void ts2_vr_screen_to_texture(void (*draw)(void), uint32_t va)
{
    static uint32_t said[8];
    int inset = xbox_vr_enabled(), i, corner = g_ts2_ui_corner;

    for (i = 0; i < 8 && said[i] && said[i] != va; i++)
        ;
    if (i < 8 && !said[i]) {
        said[i] = va;
        fprintf(stderr, "[TS2-VR] a prop's screen (sub_%08X) paints its picture into the "
                "screen's corner and copies it out%s\n", va,
                inset ? ": kept as drawn in VR, off the HUD" : "");
    }
    xbox_D3D8SetScreenInset(1);
    g_ts2_ui_corner = 1;
    draw();
    g_ts2_ui_corner = corner;
    xbox_D3D8SetScreenInset(0);
}

/* Being hit: both hands buzz, harder for a bigger hit. Health is the
 * character's float at +0x19C (its most at +0x1A0); armour, the arms'
 * float at +0x10, is taken first, so the two are watched together. (This
 * watched arms+0xA9C, which is the nearest AI path point, not health: it
 * buzzed walking past points and not when hit.) */
static void ts2_vr_hit_haptics(uint32_t arms)
{
    static uint32_t last_arms;
    static float last = -1.0f;
    uint32_t player = ts2_vr_player(), chr = player ? TS2_MEM32(player + 0x1BC) : 0;
    float h, most, armour;

    if (!arms) {                        /* out of play: the next live frame starts afresh */
        last_arms = 0;
        return;
    }
    if (!ts2_vr_ok(chr, 0x1A4) || !ts2_vr_ok(arms, 0x14))
        return;
    h = TS2_MEMF(chr + 0x19C);
    most = TS2_MEMF(chr + 0x1A0);
    armour = TS2_MEMF(arms + 0x10);
    if (!(h == h) || h < 0.0f || h > 1e6f)
        return;
    if (!(armour == armour) || armour < 0.0f || armour > 1e6f)
        armour = 0.0f;
    h += armour;
    if (arms != last_arms) {
        last_arms = arms;
        last = h;
        return;
    }
    if (last >= 0.0f && h < last - 0.01f && !(TS2_MEMF(player + 0x8F4) > 0.1f)) {
        /* A loss the game gave no rumble of its own (ts2_vr_haptics) */
        float drop = last - h, amp = 0.35f + drop / (most > 1.0f ? most : 1.0f) * 2.0f;
        amp = amp > 1.0f ? 1.0f : amp;
        xbox_vr_haptic(XBOX_VR_HAND_LEFT, amp, 0.12f, 0.0f);
        xbox_vr_haptic(XBOX_VR_HAND_RIGHT, amp, 0.12f, 0.0f);
    }
    last = h;
}

/* Each hand's gun at its weapon's own size (g_ts2_vr_gun_size). Hand 1,
 * the main gun, is the right controller's; hand 0 the left's. */
static void ts2_vr_gun_sizes(uint32_t player)
{
    int h, k;

    for (h = 0; h < 2; h++) {
        int w = player ? ts2_vr_hand_weapon(player, h) : -1;
        float s = 1.0f;
        for (k = 0; k < (int)(sizeof g_ts2_vr_gun_size / sizeof g_ts2_vr_gun_size[0]); k++)
            if (w == g_ts2_vr_gun_size[k].weapon)
                s = g_ts2_vr_gun_size[k].size;
        xbox_vr_set_gun_scale(h ? XBOX_VR_HAND_RIGHT : XBOX_VR_HAND_LEFT, s);
    }
}

static void ts2_vr_frame(void)
{
    {
        /* The wrist's two slots, for the HUD page (where this release has them). */
        static int named;
        if (!named && k_ts2_vr.wrist_calls[0]) {
            named = 1;
            xbox_vr_wrist_slot(0, "Health", 70.0f);
            xbox_vr_wrist_slot(1, "Radar (Arcade)", 26.0f);     /* Story has none */
        }
    }
    {
        /* The boss (player+0x924) set and cleared, for the headset's log. */
        static uint32_t was;
        uint32_t player = ts2_vr_player(), boss = player && ts2_vr_ok(player, 0x928) ? TS2_MEM32(player + 0x924) : 0;
        if (boss != was && k_ts2_vr_reticle[0]) {
            if (boss)
                fprintf(stderr, "[TS2-VR] boss set: %08X type %03X (state %u)\n", boss,
                        ts2_vr_ok(boss, 0x10) ? TS2_MEM32(boss + 8) : 0u, TS2_MEM32(player + TS2P_STATE));
            else
                fprintf(stderr, "[TS2-VR] boss cleared\n");
            was = boss;
        }
    }
    {
        /* The weapons' own sizes, on the DEVELOPER page from the start. */
        static int sized;
        int k;
        if (!sized) {
            sized = 1;
            for (k = 0; k < (int)(sizeof g_ts2_vr_gun_size / sizeof g_ts2_vr_gun_size[0]); k++)
                xbox_vr_menu_option(g_ts2_vr_gun_size[k].label, &g_ts2_vr_gun_size[k].size, 0.3f, 1.5f, 0.05f);
        }
    }
    ts2_vr_dump();
    ts2_vr_throw_follow();
    /* RECOMP_TS2_VR_SNAP_WALL=1 (research): the snapshots timed from the
     * start of the run, not of the level -- for the front end. */
    {
        static int wall = -1;
        if (wall < 0) {
            const char *v = getenv("RECOMP_TS2_VR_SNAP_WALL");
            wall = v && *v && strcmp(v, "0") != 0;
        }
        if (wall)
            ts2_vr_snap_test(ts2_vr_seconds());
    }
    if (k_ts2_vr.players)
        ts2_vr_state();
    {
        /* RECOMP_TS2_SLOT_NAMES=1 (research): once in a level, every weapon
         * slot's name, and what the VR's sorting makes of it (the laser
         * sight is for guns only, the wheel's kinds). */
        static int on = -1;
        uint32_t player = on > 0 ? ts2_vr_player() : 0, arms = player ? ts2_vr_arms(player) : 0;
        if (on < 0) {
            const char *v = getenv("RECOMP_TS2_SLOT_NAMES");
            on = v && *v && strcmp(v, "0") != 0;
        }
        if (arms && on == 1) {
            uint32_t s;
            on = 2;
            for (s = 0; s < k_ts2_vr.slot_count; s++) {
                uint32_t lo = k_ts2_vr.loadouts + 0x24u * s;
                fprintf(stderr, "[TS2] weapon slot %u: \"%s\" kind %d%s; weapons %d/%d\n", s,
                        ts2_vr_slot_name(s), ts2_vr_kind(ts2_vr_slot_name(s)),
                        TS2_MEM32(arms + TS2A_OWNED + 4 * s) ? " (owned)" : "",
                        (int)TS2_MEM32(lo + 8), (int)TS2_MEM32(lo + 0xC));
            }
        }
        if (arms && on == 2) {
            static uint32_t held = 0xFFFFFFFFu;
            uint32_t s = TS2_MEM32(arms + TS2A_SLOT_HELD);
            if (s != held) {
                held = s;
                fprintf(stderr, "[TS2] holding slot %u \"%s\", hand 1 weapon %d\n", s,
                        ts2_vr_slot_name(s), ts2_vr_hand_weapon(player, 1));
            }
        }
    }
    if (xbox_vr_active())
        ts2_vr_gun_sizes(ts2_vr_player());
    /* What each hand feels: the title says (ts2_vr_haptics). */
    if (xbox_vr_active()) {
        xbox_vr_set_title_haptics(1);
        ts2_vr_haptics(ts2_vr_player());
    } else if (ts2_hap_test()) {
        ts2_vr_haptics(ts2_vr_player());
    }
    if (xbox_vr_active()) {
        uint32_t player = ts2_vr_player(), arms = player ? ts2_vr_arms(player) : 0;

        if (arms && ts2_vr_live(player)) {
            if (g_ts2_vr_scene)
                xbox_vr_wheel_set_items(NULL, 0, -1);   /* no wheel during a phone call */
            else
                ts2_vr_wheel(arms);
            ts2_vr_scope(player);
            xbox_vr_set_laser_allowed(!g_ts2_vr_scene && ts2_vr_laser_gun(player, arms));
            ts2_vr_hit_haptics(arms);
        } else {
            if (g_ts2_vr_scope) {
                g_ts2_vr_scope = 0;
                xbox_vr_set_scope(0, 60.0f, 60.0f);
            }
            xbox_vr_set_laser_allowed(0);
            ts2_vr_hit_haptics(0);
            /* The crouch's lift is kept through a pause (the paused world is
             * still drawn from the head); anything else ends it. */
            if (!(player && k_ts2_vr.camera_mode && TS2_MEM32(k_ts2_vr.camera_mode) == 0 &&
                  !g_ts2_seccam && ts2_vr_ok(player, 0x15C) && TS2_MEM32(player + 0x158) != 4)) {
                g_ts2_vr_crouch_last = -1;
                g_ts2_vr_crouch_owned = 0;
                xbox_vr_set_camera_lift(0.0f);
            }
            /* Out of play (front end, cutscene, dead): nothing on the wheel,
             * the camera is the game's own, and the next level starts its
             * heading afresh. */
            xbox_vr_wheel_set_items(NULL, 0, -1);
            xbox_vr_set_camera_from_head(0);
            if (!player)
                g_ts2_vr_body_player = 0;
        }
    }
}

/* ── TimeSplitters 2: where this release's functions are ─────── */

/*
 * Everything above is the same in every release of the game; where it
 * attaches is not. config/<region>/overrides.inc, one per release, wraps
 * that release's functions with the hooks above (its camera_setup with
 * ts2_camera_setup, and so on) and holds its k_ts2_ui_places. Which release
 * src/recomp/gen was lifted from is in src/recomp/ts2_region.h, which
 * scripts/build.py writes with the lift.
 *
 * The lifter decides what not to generate by reading this file as text
 * (xboxrecomp tools/recomp/manual_scan.py) and does not follow the #include
 * below, so scripts/build.py hands it this file and the release's
 * overrides.inc as one: each release's functions, and only those, are
 * wrapped. A function goes into a release's overrides.inc only once it has
 * been found in that release by what it does. A release that has not found
 * one leaves its hook unused, and the lifted function runs as it is.
 */
#include "ts2_region.h"

#if defined(TS2_REGION_PAL)
#include "../config/pal/overrides.inc"
#elif defined(TS2_REGION_US)
#include "../config/us/overrides.inc"
#else
#error "src/recomp/ts2_region.h names no release this file knows; lift with scripts/build.py"
#endif
