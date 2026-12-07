/* timing.c - wall clock for the engine.

   The gcc build uses clock(). The 16-bit DOS build reads the 8253/8254 system
   timer (channel 0) directly, because Watcom's clock() only steps with the
   18.2 Hz BIOS tick (54.9 ms) - too coarse to time a few thousand cycles.

   Channel 0 generates that tick from the 14.31818 MHz / 12 = 1.193182 MHz PIT
   clock. The BIOS programs it in mode 3 (square wave) with divisor 65536; in
   mode 3 the counter is decremented by 2 and reloads halfway through the tick,
   so a latched value cannot say which half of the tick it is in. timing_init
   reprograms the same channel to mode 2 with the same divisor: the IRQ0 rate,
   the BIOS tick and DOS's clock are unchanged, but the counter now counts down
   by one per 0.838 us clock. Pairing a latched count with the BIOS tick then
   gives a monotonic clock whose phase inside a tick is 0.838 us.

   Tick and phase come from the same counter, so they wrap together. The only
   moment a sample can pair an old tick with a new epoch's phase is while the
   counter wraps between our two phase reads; the read is retried then. If
   channel 0 does not count at all, the BIOS mode is restored and clock() is
   used instead. */

#include "engine.h"

u32 timing_centiseconds(clock_t elapsed) {
    if (elapsed == 0) return 0;
    return (u32)(elapsed / CLOCKS_PER_SEC) * 100UL
         + (u32)(((u64)(elapsed % CLOCKS_PER_SEC) * 100UL + CLOCKS_PER_SEC / 2)
                 / CLOCKS_PER_SEC);
}

u32 timing_nps(u32 nodes, clock_t elapsed) {
    if (elapsed == 0) return 0;
    return (u32)((u64)nodes * CLOCKS_PER_SEC / (u64)elapsed);
}

#if defined(__WATCOMC__) && !defined(__386__)

#include <dos.h>
#include <conio.h>
#include <i86.h>

#define PIT_CMD 0x43
#define PIT_CH0 0x40

static u8 timer_ok;                    /* 0 = use clock() */

/* Latch channel 0, then read its low and high bytes into AX. */
static u16 pit0_latch(void);
#pragma aux pit0_latch = \
    "xor al,al" \
    "out 43h,al" \
    "in al,40h" \
    "mov ah,al" \
    "in al,40h" \
    "xchg al,ah" \
    value [ax] modify exact [ax]

u32 timing_bios_ticks(void) {
    union REGS in, out;

    in.h.ah = 0;                       /* ticks since midnight: CX:DX */
    int86(0x1a, &in, &out);
    return ((u32)out.x.cx << 16) | out.x.dx;
}

/* BIOS tick plus the phase inside the current tick. The tick is read before
   and after the first phase read: a BIOS tick that is pending when the first
   int 1A runs (the counter wrapped just before it) would otherwise pair the
   old tick with the new epoch's phase. If the tick changed, or the counter
   wrapped between the two phase reads, retry. */
static u32 tick_and_phase(u16 *phase) {
    u16 c1, c2;
    u32 t1, t2;

    for (;;) {
        t1 = timing_bios_ticks();
        c1 = pit0_latch();
        t2 = timing_bios_ticks();
        c2 = pit0_latch();
        if (t1 == t2 && (u16)(0u - c2) >= (u16)(0u - c1)) {
            *phase = (u16)(0u - c2);
            return t2;
        }
    }
}

/* One-time: mode 2, LSB then MSB, binary, divisor 65536. Verify that the
   counter moves; otherwise restore the BIOS square wave and keep clock(). */
void timing_init(void) {
    u16 c0, c1;
    i16 i;

    outp(PIT_CMD, 0x34);
    outp(PIT_CH0, 0x00);
    outp(PIT_CH0, 0x00);

    c0 = pit0_latch();
    for (i = 0; i < 16; i++) {
        c1 = pit0_latch();
        if (c1 != c0) { timer_ok = 1; return; }
    }
    outp(PIT_CMD, 0x36);
    outp(PIT_CH0, 0x00);
    outp(PIT_CH0, 0x00);
    timer_ok = 0;
}

clock_t engine_clock(void) {
    u16 phase;
    u32 t;

    if (!timer_ok) return clock();
    t = tick_and_phase(&phase);
    /* One BIOS tick is 65536 PIT counts = 65536 * 1000 / 1193182 = 54.925 ms.
       2197/40 reproduces that to 7.5 ppm with 32-bit arithmetic that cannot
       overflow for a day's tick count; the phase term uses the same scale per
       count (2197 / (40 * 65536)). Both terms are monotonic together. */
    return (clock_t)((t * 2197UL) / 40UL
                     + (phase * 2197UL) / 2621440UL);
}

/* Low 32 bits of the PIT count since the epoch: 0.838 us each, wraps after
   ~60 min. Calibration code subtracts two of these for an exact interval. */
u32 timing_counts(void) {
    u16 phase;
    u32 t;

    if (!timer_ok) return (u32)clock() * 1193UL;
    t = tick_and_phase(&phase);
    return ((t & 0xFFFFUL) << 16) | phase;
}

#define BIOS_TICKS_PER_DAY   0x1800B0UL
#define SEARCH_MAX_TICKS     0x8000UL  /* about 30 minutes, above the hard limit */

/* Read the two words without consuming the BIOS midnight flag.
   A carry or midnight reset during the read changes the high word. */
static u32 bios_data_ticks(void) {
    const volatile u16 __far *counter = MK_FP(0x40, 0x6c);
    u16 high, low;
    do {
        high = counter[1];
        low = counter[0];
    } while (counter[1] != high);
    return ((u32)high << 16) | low;
}

/* Extend the latched PIT phase between polls. A BIOS tick sampled before
   the latch gives a lower bound on how many full periods have passed. */
static u32 search_count;               /* extended 1.193 MHz count */
static u32 search_start_tick;
static u8 search_bios_mode;           /* 0 PIT only, 1 low-word check, 2 midnight window */
static u16 search_raw;                 /* last raw counter sample */

i16 timing_search_start(void) {
    u16 phase;
    u32 t, bios;
    if (!timer_ok) return 0;
    t = tick_and_phase(&phase);
    bios = bios_data_ticks();
    search_start_tick = t;
    /* The BIOS data area must agree with the anchor, allowing for a tick
       at the boundary. Keep the original PIT path on other systems. */
    search_bios_mode = 0;
    if (t < BIOS_TICKS_PER_DAY &&
        (bios == t || bios == t + 1 || (t + 1 == BIOS_TICKS_PER_DAY && bios == 0)))
        search_bios_mode = t >= BIOS_TICKS_PER_DAY - SEARCH_MAX_TICKS ? 2 : 1;
    search_count = ((t & 0xFFFFUL) << 16) | phase;
    search_raw = (u16)(0u - phase);
    return 1;
}

static u32 search_confirm_periods(void) {
    u32 tick = bios_data_ticks();
    u16 raw = pit0_latch();
    search_count += (u16)(search_raw - raw);
    search_raw = raw;

    if (tick < search_start_tick && tick < SEARCH_MAX_TICKS &&
        search_start_tick >= BIOS_TICKS_PER_DAY - SEARCH_MAX_TICKS)
        tick += BIOS_TICKS_PER_DAY;
    if (tick - search_start_tick < SEARCH_MAX_TICKS) {
        i16 missed = (i16)((u16)tick - (u16)(search_count >> 16));
        if (missed > 0) search_count += (u32)(u16)missed << 16;
    }
    return search_count;
}

u32 timing_search_counts(void) {
    const volatile u16 __far *counter = MK_FP(0x40, 0x6c);
    u16 bios_low, raw;
    if (!timer_ok) return search_count;
    if (search_bios_mode == 2) return search_confirm_periods();

    bios_low = counter[0];
    raw = pit0_latch();
    search_count += (u16)(search_raw - raw);
    search_raw = raw;
    /* Check the full tick only if the inexpensive sample is ahead. */
    if (search_bios_mode && (i16)(bios_low - (u16)(search_count >> 16)) > 0)
        return search_confirm_periods();
    return search_count;
}

#else /* gcc / 32-bit: the host clock is already fine-grained enough */

void timing_init(void) { }

clock_t engine_clock(void) { return clock(); }

/* TSC for the host microbenchmarks. clock() on a modern host resolves a few
   thousand calls as 0 ms; the time-stamp counter is cycle-exact and monotonic,
   which is what these per-call comparisons need. The TSC runs at a constant
   reference rate, so its ticks track wall time even when the core clock boosts;
   the numbers are therefore not core cycles, just a stable host yardstick. */
#if defined(__GNUC__) && (defined(__i386__) || defined(__x86_64__))
#include <x86intrin.h>
u64 timing_cycles(void) { return (u64)__rdtsc(); }
#else
u64 timing_cycles(void) { return (u64)clock() * 1000ULL; }
#endif

u32 timing_counts(void) {
    return (u32)clock() * 1193UL;      /* approximation of PIT counts */
}

i16 timing_search_start(void) { return 0; }
u32 timing_search_counts(void) { return 0; }

#endif
