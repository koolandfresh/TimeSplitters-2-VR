/*
 * guest_lock_wake -- a host thread waiting for the guest lock gets it when it
 * is let go, not at its next look.
 *
 * One thread holds the guest lock as a title's main thread does and runs a
 * loop with a back edge in it (RECOMP_BACKEDGE's test, then
 * recomp_guest_backedge_yield). A second, a host thread as the vblank's is,
 * asks for the lock every few milliseconds (xbox_GuestLockEnterTimed), holds
 * it for a moment and lets it go. Measured: how long each ask waited, and
 * how long the holder was away at each hand-over.
 *
 *   guest_lock_wake_test          the wake on (RECOMP_GUEST_WAKE unset)
 *   guest_lock_wake_test polled   the old way, to compare (never fails on time)
 *
 * No game, no guest memory: the lock alone.
 */
#ifdef _WIN32
#include <windows.h>
#else
#include "win32_compat.h"
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void xbox_GuestLockInit(void);
void xbox_GuestLockEnter(void);
void xbox_GuestLockLeave(void);
int  xbox_GuestLockEnterTimed(DWORD ms);
extern volatile int32_t g_guest_lock_waiters;
void recomp_guest_backedge_yield(void);

/* What a title's lifted code gives the kernel library, its table of
 * functions: none here. */
void *recomp_lookup(ULONG address) { (void)address; return NULL; }
void *recomp_lookup_manual(ULONG address) { (void)address; return NULL; }

static double now_ms(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart)
        QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

#define ASKS 150

static volatile LONG g_stop;
static volatile LONG g_shared;          /* written only under the lock */
static double g_wait[ASKS];
static int g_asked, g_got;

static DWORD WINAPI host_thread(LPVOID p)
{
    int i;
    (void)p;
    Sleep(50);                          /* the holder is in its loop by now */
    for (i = 0; i < ASKS; i++) {
        double t0 = now_ms();
        g_asked++;
        if (xbox_GuestLockEnterTimed(200)) {
            LONG seen;
            g_wait[g_got++] = now_ms() - t0;
            seen = g_shared;            /* an interrupt's work: a moment under the lock */
            g_shared = seen + 1;
            xbox_GuestLockLeave();
        }
        Sleep(3);                       /* the holder runs on between asks */
    }
    InterlockedExchange(&g_stop, 1);
    return 0;
}

static int cmp(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

int main(int argc, char **argv)
{
    int polled = argc > 1 && !strcmp(argv[1], "polled");
    HANDLE th;
    double away = 0.0, away_max = 0.0, sum = 0.0;
    unsigned long handovers = 0, spins = 0;
    volatile unsigned sink = 0;
    int i, fail = 0;

#ifdef _WIN32
    _putenv("RECOMP_GUEST_LOCK=1");
    _putenv(polled ? "RECOMP_GUEST_WAKE=0" : "RECOMP_GUEST_WAKE=1");
#else
    setenv("RECOMP_GUEST_LOCK", "1", 1);
    setenv("RECOMP_GUEST_WAKE", polled ? "0" : "1", 1);
#endif
    xbox_GuestLockInit();
    xbox_GuestLockEnter();              /* the title's main thread */
    th = CreateThread(NULL, 0, host_thread, NULL, 0, NULL);
    if (!th) {
        fprintf(stderr, "FAIL: no thread\n");
        return 1;
    }
    while (!g_stop) {
        /* The body of a lifted loop: 0.15 ms of work with no back edge in
         * it -- a draw's worth of the runtime's own code, where a title's
         * thread cannot let go -- then the back edge. A waiter's 50 yields
         * are over long before, so the old way it is asleep by now. */
        double until = now_ms() + 0.15;
        while (now_ms() < until)
            for (i = 0; i < 64; i++)
                sink += (unsigned)i * 2654435761u;
        spins++;
        if (g_guest_lock_waiters) {
            double t0 = now_ms(), d;
            LONG before = g_shared;
            recomp_guest_backedge_yield();
            d = now_ms() - t0;
            if (g_shared != before) {   /* the host thread ran: a hand-over */
                handovers++;
                away += d;
                if (d > away_max)
                    away_max = d;
            }
        }
    }
    WaitForSingleObject(th, 5000);
    xbox_GuestLockLeave();

    qsort(g_wait, (size_t)g_got, sizeof g_wait[0], cmp);
    for (i = 0; i < g_got; i++)
        sum += g_wait[i];
    printf("guest_lock_wake (%s): %d of %d asks got the lock; waited %.3f ms on average, %.3f half, "
           "%.3f at 9 in 10, %.3f at most; the holder handed over %lu times, away %.3f ms on average, "
           "%.3f at most; its loop ran %lu times\n",
           polled ? "polled, the old way" : "woken", g_got, g_asked,
           g_got ? sum / g_got : 0.0, g_got ? g_wait[g_got / 2] : 0.0,
           g_got ? g_wait[g_got * 9 / 10] : 0.0, g_got ? g_wait[g_got - 1] : 0.0,
           handovers, handovers ? away / (double)handovers : 0.0, away_max, spins);

    if (g_got != g_asked) {
        fprintf(stderr, "FAIL: %d asks gave up\n", g_asked - g_got);
        fail = 1;
    }
    if (g_shared != g_got) {
        fprintf(stderr, "FAIL: the count under the lock is %ld, not %d\n", (long)g_shared, g_got);
        fail = 1;
    }
    if (!polled && g_got && g_wait[g_got / 2] > 0.5) {
        /* Woken, half the asks are served in well under the old millisecond
         * look; a loaded machine is allowed a long tail, not a long middle. */
        fprintf(stderr, "FAIL: half the asks waited over 0.5 ms (%.3f): the waiter is not woken\n",
                g_wait[g_got / 2]);
        fail = 1;
    }
    return fail;
}
