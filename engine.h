#ifndef ENGINE_H
#define ENGINE_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdarg.h>
#include <stdint.h>
#if defined(__WATCOMC__)
#include <process.h>
#define DBG_PID() ((long)getpid())
#elif defined(_MSC_VER) || defined(__MINGW32__)
#include <process.h>
#define DBG_PID() ((long)_getpid())
#else
#include <unistd.h>
#define DBG_PID() ((long)getpid())
#endif

/* Fixed-width integer types. On the 16-bit target `int` is 16-bit, `long` is
   32-bit and `long long` is 64-bit, so i16/i32/u64 (etc.) are byte-identical
   to the types the engine already uses there - zero codegen change. On the
   gcc build they PIN the widths to match the target exactly (gcc's int/long
   are wider), so the two builds stay deterministic by construction. */
typedef int8_t    i8;
typedef uint8_t   u8;
typedef int16_t   i16;
typedef uint16_t  u16;
typedef int32_t   i32;
typedef uint32_t  u32;
typedef int64_t   i64;
typedef uint64_t  u64;

#include "tune.h"

/* Calibration builds emit byte IDs to the Nimbus' otherwise-unused port E9.
   MAME debugger watchpoints attach exact CPU total-cycle values to them. */
#ifdef MAME_MARKERS
void mame_mark(u8 id);
#define MAME_MARK(id) mame_mark((u8)(id))
#else
#define MAME_MARK(id) ((void)0)
#endif

enum { EMPTY = 0, WP = 1, WN = 2, WB = 3, WR = 4, WQ = 5, WK = 6,
       BP = 9, BN = 10, BB = 11, BR = 12, BQ = 13, BK = 14 };

#define CO(p) ((p) & 8)      /* 0 = white, 8 = black */
#define TY(p) ((p) & 7)

/* move encoding (16-bit unsigned int)
   bits 0..5   from square (compact rank*8+file, 0..63)
   bits 6..11  to square (compact)
   bits 12..15 flags (MF_*, distinct values compared via mfl())

   flags: 0 = quiet/capture, 1..4 = promote to N/B/R/Q
   (piece type = flag + 1), 5 = en passant, 6 = castling */
#define MF_PROMO_N 1
#define MF_PROMO_B 2
#define MF_PROMO_R 3
#define MF_PROMO_Q 4
#define MF_EP      5
#define MF_CASTLE  6

#define sq2c(s)  (((s) & 7) | (((s) >> 1) & 56))    /* 0x88 sq -> compact 0..63 */
#define c2sq(c)  (((c) & 7) | (((c) & 56) << 1))    /* compact -> 0x88 sq */
#define mfl(m)   (((u16)(m) >> 12) & 0xF)
#define mfrom(m) c2sq((u16)(m) & 0x3F)
#define mto(m)   c2sq((((u16)(m) >> 6) & 0x3F))
#define ispromo(m) (mfl(m) >= MF_PROMO_N && mfl(m) <= MF_PROMO_Q)
#define mpro(m, col) (ispromo(m) ? ((col) | (mfl(m) + 1)) : 0)  /* promo piece, col 0/8 */
#define MK(t, f, fl, pr) ((u16)((sq2c(f) & 0x3F) | \
                          ((sq2c(t) & 0x3F) << 6) | \
                          ((((pr) ? (i16)(TY(pr) - 1) : (i16)(fl)) & 0xF) << 12)))

/* Position signature (incremental Zobrist, 64-bit). STORAGE DECISION: a single
   unsigned long long beats four separate 16-bit words on BOTH builds. Verified
   by disassembly: Open Watcom 16-bit already lowers a u64 XOR to four native
   word XORs and u64 == to four short-circuited word cmp/jne - identical to
   hand-split four-16-bit codegen - while gcc keeps a single native 64-bit op.
   So four-16-bit buys nothing on the target and loses on gcc. The collision
   safety of 64 bits (vs the old 32-bit FNV) also lets g_sigs/rep_path store
   the full signature. */
typedef u64 Sig;

typedef struct {
    i16 board[128];   /* 0x88 board */
    i16 side;         /* 0 white, 1 black */
    i16 castle;       /* bit0 WK bit1 WQ bit2 BK bit3 BQ */
    i16 ep;           /* en-passant target square, or -1 */
    i16 ks[2];        /* king squares */
    Sig sig;          /* incremental Zobrist signature of this position */
} Pos;

/* Save the parent signature once; undo must not repeat the far-key walk. */
typedef struct { i16 cap, castle, ep; Sig sig; } Undo;

#define MG_TT      0   /* transposition-table move */
#define MG_CAPS    1   /* captures/promotions, MVV-LVA selection */
#define MG_KILLERS 2   /* two quiet killers */
#define MG_LATE_CAPS 3 /* SEE-losing captures deferred behind killers */
#define MG_QUIETS  4   /* remaining quiets (as generated) */
#define MG_DONE    5

/* staged move generator state (see chess.c). One per active search node. */
typedef struct {
    u16 *list;        /* active move list (movebuf[ply]) */
    i16 n;            /* number of moves in the active list */
    i16 idx;          /* next index to consider */
    i16 stage;        /* MG_TT .. MG_DONE */
    u16 ttm;          /* transposition-table move (0 = none for now) */
    u16 k0, k1;       /* killer moves (0 = none) */
    u16 cm;           /* counter move: refuted the opponent's last move (0 = none) */
    u16 fm;           /* follow-up move: refuted our own move two plies back */
    i16 previous_to;  /* compact destination of the previous move, or -1 */
    i16 defer_losing; /* try killers before selected SEE-losing captures */
    i16 capture_end;  /* start of deferred captures in the active list */
} MGen;

#define MAXPLY 32         /* killers[] rows; movebuf rows cover ply 0..MAXPLY-1 */
#define MAX_G_SIGS 128    /* game-history position signatures. A capture or pawn
                             move irreversibly changes the position, so history
                             BEFORE the last zeroing move can never be a
                             threefold partner; apply_move clears it there. And
                             the 50-move rule (MAX_HALF=100) bounds the quiet
                             stretch after a zeroing move, so 128 entries is
                             provably enough (1024 was 8 KB of far data). */
#define MAX_REP_PATH 64   /* search-line repetition signatures */
#define MAX_HALF 100      /* half-moves before the 50-move rule declares a draw */

/* The UCI front end exists for OpenBench's fastchess, which only speaks UCI.
   The 16-bit build is driven by CECP (WinBoard, DOSBox and the emulator
   harnesses), and DGROUP cannot spare the option strings, so the handshake and
   the position/go parsers compile only into the native build. `uci_mode` stays
   declared everywhere (search.c prints its `info` lines when it is set). */
#if defined(__WATCOMC__) && defined(__I86__)
#define PROTO_UCI 0
#else
#define PROTO_UCI 1
#endif

/* 16-bit evaluation score. All eval/search scores (alpha/beta/best/root
   scores) live in this type so the gcc (32-bit int) build does the SAME i16
   arithmetic as the 16-bit target (where int is already 16-bit), keeping the
   two builds deterministic by construction. INF/MATE fit: 29000/30000 < 32767. */
typedef i16 Score;

#define INF  30000
#define MATE 29000

#define TIME_MARGIN_MS 30               /* stop searching this many ms early so the
                                           move is reported before the clock runs out.
                                           Must exceed Windows' clock() granularity
                                           (~15.6 ms) + output overhead or we lose on
                                           time at tight clocks. The DOS PIT clock
                                           resolves ~1 ms, so it is conservative there. */

/* ---- profiling / vclock call counters ----
   Compiled in with -DPROFILE (`make profile`, build.ps1 -Profile) or -DVCLOCK
   (the gcc build, where the virtual clock charges the weighted model). Normal
   16-bit builds expand PCOUNT to nothing, so the counters cost zero cycles. */
#if defined(PROFILE) || defined(VCLOCK)
#define PCOUNT(c) (c)++
extern i32 c_anodes;        /* alphabeta entry */
extern i32 c_qnodes;        /* qsearch entry */
extern i32 c_nextmove;      /* next_move entry */
extern i32 c_nm_tt;         /* next_move: TT-stage returns */
extern i32 c_nm_capscan;    /* next_move: capture-stage candidate comparisons */
extern i32 c_nm_qscan;      /* next_move: quiet-stage score computations */
extern i32 c_nm_qsort;      /* next_move: quiet-stage sort comparisons */
extern i32 c_nm_qret;       /* next_move: quiet-stage moves returned */
extern i32 c_nm_killer;     /* next_move: killer validations (quiet_killer_ok) */
extern i32 c_make;          /* do_make entry */
extern i32 c_undo;          /* undo_move entry */
extern i32 c_gen_moves;     /* gen_moves entry */
extern i32 c_gen_caps;      /* gen_caps entry */
extern i32 c_gen_quiets;    /* gen_quiets entry */
extern i32 c_nn_make;       /* nnue_make entry */
extern i32 c_nn_undo;       /* nnue_undo entry */
extern i32 c_nn_eval;       /* nnue_eval entry */
extern i32 c_refresh;       /* feature-row deltas applied (nn_delta_apply) */
extern i32 c_flip;          /* mirror-flip recompute paths (nnue_make) */
extern i32 c_isattacked;    /* is_attacked entry */
extern i32 c_rep_scan, c_rep_upscan, c_rep_lookup;
extern i32 c_possig;        /* pos_sig entry */
extern i32 c_see, c_see_step; /* SEE entry / least-attacker scan */
extern i32 c_lmp_probe;     /* board-only legality and check probe */
extern i32 c_see_probe;     /* board-only check after a failed shallow PVS SEE */
extern i32 c_tt_probe;      /* transposition-table probe entry */
extern i32 c_tt_store;      /* transposition-table store entry */
extern i32 c_tt_eval;       /* eager static-eval store attempts */
extern i32 c_q_eval_probe;  /* recursive quiescence cache probes */
extern i32 c_tt_hit;        /* TT probe hits seen by the search */
extern i32 c_tt_cut;        /* TT cutoffs taken */
#ifdef PROFILE
int profile(int depth);
#endif
#else
#define PCOUNT(c) ((void)0)
#endif

/* ---- shared globals ---- */
extern i16 g_half, g_full;              /* halfmove clock, fullmove number */
extern Sig g_sigs[MAX_G_SIGS];          /* position signatures for repetition */
extern i16 g_sigs_n;
extern u16 movebuf[32][256];            /* move lists, one row per search ply + aux */
extern volatile i16 stop_now;
extern clock_t deadline, soft_deadline; /* engine_clock() ticks; 0 = no limit */
void search_set_limits(i32 soft_ms, i32 hard_ms);
void search_set_node_limit(i32 nodes);  /* `go nodes N`; 0 = no limit */
extern i16 post_on;
/* 1 while the session speaks UCI (OpenBench/fastchess send `uci` first).
   thinking output switches to `info ...` lines; CECP's `post` stays as-is. */
extern i16 uci_mode;

/* ---- timing.c (wall clock) ---- */
void timing_init(void);              /* one-time: 8253/8254 ch0 mode 2 on DOS */
clock_t engine_clock(void);          /* monotonic, CLOCKS_PER_SEC units */
u32 timing_counts(void);             /* PIT counts, 0.838 us each (wraps ~60 min) */
u64 timing_cycles(void);             /* native x86 TSC; host microbenchmarks only */
u32 timing_centiseconds(clock_t elapsed); /* rounded, for diagnostic output */
u32 timing_nps(u32 nodes, clock_t elapsed); /* zero when no tick has elapsed */

/* Native builds and Nimbus marker builds include the microbenchmarks. A DOS
   build without markers includes them only when requested. */
#if (!defined(__WATCOMC__) || defined(__386__) || defined(MAME_MARKERS)) && !defined(MICROBENCH)
#define MICROBENCH
#endif

/* Microbenchmark clock (`sbench`, `nbench`, `fbench`). The 16-bit target has
   engine_clock() at 0.838 us and accumulates milliseconds; a host clock()
   resolves a few thousand calls as 0 ms, so the native build counts TSC
   ticks instead. BENCH_PER turns either accumulator into its per-call figure:
   microseconds on the target, TSC cycles on the host. */
#if defined(__WATCOMC__) && !defined(__386__)
typedef clock_t BenchTick;
#define BENCH_NOW()          engine_clock()
#define BENCH_ACC(t0, t1)    ((i32)(u16)((t1) - (t0)) * 1000 / CLOCKS_PER_SEC)
#define BENCH_PER(total, n)  ((long)((total) * 1000L / (n)))
#define BENCH_UNIT           "us/call"
#else
typedef u64 BenchTick;
#define BENCH_NOW()          timing_cycles()
#define BENCH_ACC(t0, t1)    ((i32)((t1) - (t0)))
#define BENCH_PER(total, n)  ((long)((total) / (n)))
#define BENCH_UNIT           "cyc/call"
#endif

/* Benchmark sink: gcc hoists a call whose result is unused when it can prove
   the callee is pure (is_attacked, the forward pass), which turns a timed loop
   into an empty one. BENCH_PROBE consumes the result through an empty asm that
   also clobbers memory, so the call has to be re-executed every iteration.
   On the 16-bit target it is a plain `(void)` cast: identical codegen. */
#if defined(__WATCOMC__)
#define BENCH_PROBE(x)       ((void)(x))
#else
#define BENCH_PROBE(x) \
    do { i16 bench_v_ = (i16)(x); \
         __asm__ __volatile__("" : "+r"(bench_v_) : : "memory"); } while (0)
#endif
/* Search clock: anchor once per move, then one cheap latch per poll (16-bit
   builds). timing_search_start returns 0 when no PIT timer is available. */
i16 timing_search_start(void);
u32 timing_search_counts(void);
u32 timing_bios_ticks(void);         /* BIOS tick count (DOS calibration only) */

/* ---- search.c ---- */
void do_make(Pos *p, u16 m, Undo *u);
void do_make_mover(Pos *p, u16 m, i16 from, i16 piece, Undo *u);
void undo_move(Pos *p, u16 m, Undo *u);
i16 nm_make(Pos *p);            /* expire EP, flip side/key; return saved EP */
void nm_undo(Pos *p, i16 ep);    /* restore the EP returned by matching make */
i16 is_attacked(Pos *p, i16 sq, i16 by);
#ifdef ASM_ISATTACKED
/* -AsmAttack builds: hand-written hot path (attack_opt.asm). */
i16 is_attacked_asm(Pos *p, i16 sq, i16 by);
#endif
#ifdef ATK_DIFF
/* -AtkDiff builds: C reference for the differential test (attack_ref.c). */
i16 is_attacked_c(Pos *p, i16 sq, i16 by);
i16 is_attacked_lines_c(Pos *p, i16 sq, i16 by);
int attack_selftest(void);
#endif
i16 see_ge(Pos *p, u16 m, i16 threshold);
/* Squares and piece codes for an ordinary non-king move on the current board. */
i16 see_ge_ordinary(Pos *p, i16 threshold, i16 from, i16 to, i16 pc, i16 cap);
/* A move can expose its own king only when its from-square shares a rank,
   file, or diagonal with that king.  The relation depends solely on the
   signed 0x88-square difference; the valid range (-119..119) has no aliases
   when cast to u8.  Keep this lookup inline in the search hot path: the old
   out-of-module helper compiled to a 71-byte far routine on 16-bit Watcom. */
extern u8 king_line[256];
extern i8 king_ray_stride[256]; /* signed byte stride on the word board */
enum {
    KING_RAY = 1,
    KING_ADJACENT = 2, /* also tested by attack_opt.asm */
    KING_KNIGHT = 4,
    KING_DIAGONAL = 8,
    KING_STRAIGHT = 16,
    KING_WHITE_PAWN = 32,
    KING_BLACK_PAWN = 64
};
i16 gen_moves(Pos *p, u16 *list);
#ifdef ASM_GENCAPS
/* -AsmGenCaps builds: hand-written capture generator (gen_opt.asm).  The move
   encoding tables are byte-indexed by the doubled 0x88 square. */
i16 gen_caps_asm(Pos *p, u16 *list);
extern u16 mf[128];
extern u16 mt[128];
#endif
#ifdef GENCAPS_DIFF
/* -GenCapsDiff builds: C reference for the differential test (gen_ref.c). */
i16 gen_caps_c(Pos *p, u16 *list);
int gencaps_selftest(void);
#endif
Sig pos_sig(Pos *p);
u16 repetition_move(Pos *p, Sig target);
void search_root(Pos *p, i16 maxdepth);
u16 think(Pos *p, i16 maxdepth);
u16 think_banked(Pos *p, i16 maxdepth, i16 banked);
void search_clear_ordering(void);  /* clear killers and quiet history on game/position reset */

/* quiet-history move-ordering table. Indexed by side to move (2), moving
   piece type-1 (6) and destination square in compact 0..63 (the move already
   stores it in bits 6..11, so `(m >> 6) & 0x3F` is free). 2*6*64 i16 = 1536 B
   near: the hottest ordering path (every quiet at every node), so it must be
   fast near data - and at 72% DGROUP there is room. Values are bonus/penalty
   sums clamped to +-QH_MAX; the -32000 selection sentinel in next_move stays
   strictly below any stored value so no valid quiet is ever skipped. */
#define QH_MAX 512
extern i16 qhist[2][6][64];
#define REPLY_HIST_MAX 64
#define REPLY_HIST_SCALE 4
/* Side to move, opponent's last destination, and the reply destination. */
#if defined(__WATCOMC__) && defined(__I86__)
extern i8 _far reply_history[2][64][64];
#else
extern i8 reply_history[2][64][64];
#endif
#define FM_BONUS (QH_MAX + REPLY_HIST_SCALE * REPLY_HIST_MAX + 1)
#define CM_BONUS (FM_BONUS + 1)  /* both replies outrank ordinary history */
/* counter/follow-up ordering: for each previous move (destination in compact
   0..63, moving piece type-1 + 6 for black) the quiet reply that last cut it
   off. `counter_move` is keyed by the opponent's last move, `follow_move` by
   our own move two plies back (the move that refuted our previous plan).
   2 * 64*12*2 = 3072 B near for the same reason as qhist: one compare per
   quiet candidate in the scorer. 0 = unknown. */
#define CMI(pc) ((i16)(TY(pc) - 1 + (CO(pc) ? 6 : 0)))
extern u16 counter_move[64][12];
extern u16 follow_move[64][12];
void lmr_build(void);             /* one-time LMR log-table generator (dedicated init) */
#ifdef MAME_MARKERS
int tt_bench(void);
#endif
int bench(int depth);
int profile(int depth);
#ifdef MICROBENCH
int sbench(void);
#endif
#ifdef TIME_TEST
int time_selftest(void);
i16 vclock_selftest(void);
#endif

/* ---- xboard.c ---- */
#ifdef DBG_LOG
void dbgf(const char *fmt, ...);          /* protocol log (chess_debug_*.txt) */
#else
#define dbgf(...) ((void)0)              /* release: no log, no format strings */
#endif
void xb_outf(const char *fmt, ...);
int xboard_main(void);

/* ---- NNUE eval (nnue.c) ----
   One-hot 704-feature net (12 piece types, king file folded to a-d, pawns on
   48 squares), 704 -> 2N -> 1 with the two perspectives sharing one weight
   matrix. Weights are i8 and live far on the 16-bit target (see NNUE.md).
   Single architecture (blob version 2, ReLU^2): accumulator x256,
   act = clamp(acc,0,255), the forward table stores (act^2 * w2) >> 9.
   w2 stays x64 and the bias stays x8192, so the total is log2(64 * 256^2 /
   256) = 14 bits: the pre-shift is 9 (not 8 - 8 would over-size the output
   2x). It keeps the table magnitudes identical to the old linear net (max
   255^2*127>>9 = 16129) and fits i16. score = out >> 5 (1.0 = 256 cp). */
#define NNUE_FEATURES    704
#define NNUE_N           64
#define NNUE_NET_VERSION 8    /* per-neuron signed activation LUTs; accepts shared v7/v5/v2 */
#define NNUE_LEGACY_VERSION 2 /* sparse own-king rows; remapped once at load */
#define NNUE_SCALE_SHIFT 5    /* out >> 5 = centipawns (trainer: 1.0 net output = 256 cp) */
#define NNUE_ACT2_SHIFT  9    /* forward table pre-shift: (act^2*w2)>>9, w2 x64, 1.0 = 256 cp */
#define NNUE_W1_SIZE     45056L  /* NNUE_FEATURES * NNUE_N, long so 16-bit ints don't wrap */
#define NNUE_W2_SIZE     128     /* 2 * NNUE_N */
extern i16 nnue_enabled;     /* a net is loaded */
extern i16 nnue_active;      /* incremental accumulators are live (during search) */
void nnue_reset(Pos *p);
/* Make records pending deltas; eval materializes the required accumulator
   chain. Undo restores the parent ply without applying unused deltas. */
void nnue_make(Pos *p, u16 m, Undo *u);
void nnue_undo(Pos *p);
Score nnue_eval(Pos *p);
int nnue_load(const char *path);
int nnue_ensure_loaded(const char *path);
int nnue_ensure_default(void);
void nnue_tables_init(void);   /* one-time table builds (rowtab/fwd/castle) after net load */
#ifdef NN_TEST
int nnue_selftest(const char *fen);
#endif
#ifdef MICROBENCH
int nnue_bench(void);
int nnue_fwd_bench(void);   /* forward-pass micro-benchmark (fbench) */
#endif

/* Memory budget probe (mem.c): `chess memprobe`.  On the 16-bit target it reads
   the live DOS memory map; on the host build it predicts the image's free space
   from chess.map and warns under 10 KB / fails under 4 KB.  Returns 1 on
   failure. */
int mem_probe(void);

/* ---- transposition table (tt.c) ----
   One far 64 KB table on the 16-bit target (4096 x 16-byte entries), plain
   array on gcc. Probe/store keyed on the full Pos.sig; see tt.c. */
enum { TT_EXACT = 0, TT_LOWER = 1, TT_UPPER = 2, TT_NONE = 3 };
/* Probe returns the selected slot even on a miss, for later writes.
   Eval validity is independent of the search bound/depth. */
typedef struct {
    u16 move;
    Score score, eval;
    i16 flag, depth;
    u16 slot;
    i16 eval_valid;
} TTData;
void tt_clear(void);                                    /* empty the table */
void tt_new_search(void);                               /* advance the game-search generation */
i16 tt_probe(Pos *p, i16 ply, TTData *data);             /* 1 = hit */
Score tt_recursive_qeval(Pos *p);                      /* cached NNUE eval */
void tt_store_eval(Pos *p, u16 slot, Score eval);
void tt_store_slot(Pos *p, u16 slot, u16 move, i16 depth, Score score, i16 flag,
                   i16 ply, Score eval, i16 eval_valid);
void tt_store(Pos *p, u16 move, i16 depth, Score score, i16 flag, i16 ply,
              Score eval, i16 eval_valid);

/* ---- virtual time clock (vclock.c) ----
   VirtualTime=1 makes the engine ignore the GUI's time commands and pace
   itself against a 40/2h + 20/1h repeating control using a per-CPU cycle
   model (CPU_model + CPU_KHz). See TESTING.md.
   The model reads the PCOUNT operation counters, so it exists only in
   VCLOCK builds (the native build). The 16-bit engine paces itself with its
   real clock instead; a DOS build without VCLOCK leaves vtime_mode off. */
enum { VCPU_80286 = 0, VCPU_8088, VCPU_8086, VCPU_80186 };
extern i16 vtime_mode;       /* 1 = virtual clock active (ignore GUI time) */
extern i32 vcpu_khz;        /* CPU clock in KHz (cycles per ms); i32: 50000 KHz overflows a 16-bit int */
extern i16 vcpu_model;       /* VCPU_* */
extern i32 vtotal_nodes;     /* nodes searched so far in the current move */
void vclock_set_model(const char *name);
void vclock_set_khz(i32 khz);
void vclock_set_enabled(const char *val);
void vclock_newgame(void);              /* reset the period clock for a new game */
void vclock_reset(void);                /* reset per-move state + counters before a move */
/* Common allocation: soft = half the normal slice, hard = 1.75x the slice,
   bounded by the bank minus reserve. The last move can use that whole bank. */
void time_limits_ms(i32 remaining_ms, i16 moves_left, i32 increment_ms,
                    i32 *soft_ms, i32 *hard_ms);
void vclock_limits_ms(i32 *soft_ms, i32 *hard_ms); /* refills periods */
void vclock_set_limits(i32 soft_ms, i32 hard_ms);
i16 vclock_soft_hit(void);             /* checked only after a completed depth */
i16 vclock_soft_retry_stop(void);      /* soft reached with a separate hard cap */
i16 vclock_budget_hit(void);           /* hard limit; checked during search */
i32 vclock_elapsed_ms(void);           /* current move's modeled time; does not charge the bank */
i32 vclock_charge(void);                /* deduct the move's consumed time; returns consumed ms */
#ifdef VCLOCK
i32 vclock_est_nps(i32 nodes);          /* weighted-model NPS for the modeled CPU (bench output) */
i16 vclock_calcheck(i32 nodes);         /* absolute-level gate: model vs dated emulator totals */
int calcheck(void);                     /* `chess calcheck`: bench 4 then the gate */
#endif

/* ---- chess.c (board, movegen, eval, FEN) ---- */
void parse_fen(Pos *p, const char *s);
Score evaluate(Pos *p);
void zob_init(void);              /* one-time Zobrist key tables (dedicated init) */
i16 gen_caps(Pos *p, u16 *list);
i16 gen_quiets(Pos *p, u16 *list);
void mgen_init(MGen *g, i16 ply, u16 k0, u16 k1, u16 ttm, u16 cm, u16 fm);
void mgen_init_evasions(MGen *g, i16 ply);
u16 next_move(Pos *p, MGen *g);
u16 next_qcapture(Pos *p, MGen *g);

#endif
