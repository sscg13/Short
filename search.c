/* search.c - alpha-beta search and iterative deepening */

#include "engine.h"

#ifdef TUNE
#include <errno.h>
#define TUNE_DEFINE(name, value, min, max, step) i16 name = value;
SEARCH_TUNABLES(TUNE_DEFINE)
#undef TUNE_DEFINE

typedef struct {
    const char *name;
    i16 *value;
    i16 min, max, step;
} TuneParam;

#define TUNE_ENTRY(name, value, min, max, step) { #name, &name, min, max, step },
static const TuneParam tune_params[] = { SEARCH_TUNABLES(TUNE_ENTRY) };
#undef TUNE_ENTRY
#define TUNE_COUNT ((i16)(sizeof tune_params / sizeof tune_params[0]))

void search_tune_features(void) {
    i16 i;
    for (i = 0; i < TUNE_COUNT; ++i) {
        const TuneParam *p = &tune_params[i];
        xb_outf("feature option=\"%s -spin %d %d %d\"",
                p->name, *p->value, p->min, p->max);
    }
}

/* The UCI spelling of the same list (`uci` handshake). */
void search_tune_uci_features(void) {
    i16 i;
    for (i = 0; i < TUNE_COUNT; ++i) {
        const TuneParam *p = &tune_params[i];
        xb_outf("option name %s type spin default %d min %d max %d",
                p->name, *p->value, p->min, p->max);
    }
}

void search_tune_spsa(void) {
    i16 i;
    for (i = 0; i < TUNE_COUNT; ++i) {
        const TuneParam *p = &tune_params[i];
        printf("%s, int, %d, %d, %d, %d, 0.002\n",
               p->name, *p->value, p->min, p->max, p->step);
    }
}

static i16 tune_name_equal(const char *a, const char *b) {
    while (*a && *b) {
        char ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
        if (ca != cb) return 0;
    }
    return *a == *b;
}

i16 search_tune_option(const char *name, const char *value) {
    i16 i;
    for (i = 0; i < TUNE_COUNT; ++i) {
        const TuneParam *p = &tune_params[i];
        if (tune_name_equal(name, p->name)) {
            char *end;
            long v;
            if (!value) return -1;
            errno = 0;
            v = strtol(value, &end, 10);
            if (end == value || errno == ERANGE) return -1;
            while (*end == ' ' || *end == '\t') ++end;
            if (*end || v < p->min || v > p->max) return -1;
            if (*p->value != (i16)v) {
                *p->value = (i16)v;
                lmr_build();  /* refresh LMR and SEE tables outside search */
                tt_clear();
                search_clear_ordering();
            }
            return 1;
        }
    }
    return 0;
}
#endif

volatile i16 stop_now = 0;
clock_t deadline = 0, soft_deadline = 0; /* absolute engine_clock() ticks */

#if defined(__WATCOMC__) && !defined(TIME_TEST)
/* 16-bit clock: compare 1.193 MHz counts so the per-node poll is one latch.
   0 falls back to the ms deadline (used above ~25 min, where count wrap
   safety runs out). */
static u32 hard_deadline_counts;
#define COUNT_DEADLINE_MAX_MS 1500000L
#endif

/* Host-clock poll stride. 1024 native nodes are still well under a
   millisecond, while the Windows clock resolves ~15.6 ms; TIME_TEST's fake
   clock is indexed by node count, so it keeps 64 to exercise a stop inside a
   depth. */
#if defined(TIME_TEST)
#define REAL_POLL_MASK 63
#else
#define REAL_POLL_MASK 1023
#endif

/* Convert without overflowing ms * CLOCKS_PER_SEC on 32-bit hosts. Limits
   are set once per move; the search only compares native clock_t values. */
static clock_t ms_ticks(i32 ms) {
    clock_t ticks = (clock_t)(ms / 1000) * CLOCKS_PER_SEC
                 + (clock_t)(ms % 1000) * CLOCKS_PER_SEC / 1000;
    return ticks > 0 ? ticks : 1;
}

void search_set_limits(i32 soft_ms, i32 hard_ms) {
    if (hard_ms > 0) {
        clock_t now = engine_clock();
        deadline = now + ms_ticks(hard_ms);
        soft_deadline = soft_ms > 0 ? now + ms_ticks(soft_ms) : 0;
#if defined(__WATCOMC__) && !defined(TIME_TEST)
        if (hard_ms <= COUNT_DEADLINE_MAX_MS && timing_search_start())
            hard_deadline_counts = timing_search_counts()
                                 + (u32)hard_ms * 1193UL;
        else
            hard_deadline_counts = 0;
#endif
    } else {
        deadline = soft_deadline = 0;
#if defined(__WATCOMC__) && !defined(TIME_TEST)
        hard_deadline_counts = 0;
#endif
    }
}

/* `go nodes N`: the whole move may search N nodes. think() turns the total
   into a per-depth allowance (node_cap), so the count a node sees is still the
   per-depth one and nothing is added to the per-node path beyond one compare
   against a near word. 0 (every other entry point) disables the check. */
static i32 node_limit;                  /* whole-move budget, 0 = none */
static i32 node_cap;                    /* remaining allowance this depth */

void search_set_node_limit(i32 nodes) {
    node_limit = nodes > 0 ? nodes : 0;
    node_cap = 0;
}

#ifdef TIME_TEST
static i16 time_test_depth, time_test_clock_calls, time_test_fake_clock;
static clock_t time_test_clock(void);
#define search_clock() time_test_clock()
#else
#define search_clock() engine_clock()
#endif

#if defined(PROFILE) || defined(VCLOCK)
i32 c_anodes = 0;                   /* alphabeta entries */
i32 c_rep_scan = 0, c_rep_upscan = 0, c_rep_lookup = 0;
i32 c_qnodes = 0;                   /* qsearch entries */
i32 c_lmp = 0;                      /* late-move prunes taken */
i32 c_lmp_probe = 0;                /* board-only tests of late quiets */
i32 c_see_probe = 0;                /* board-only tests after a failed PVS SEE */
#endif

static i32 nodes_search;
static Sig rep_path[MAX_REP_PATH];   /* position sigs along the current search line */
static i16 rep_n;

/* Current node is the last rep_path entry. A null move starts a new history
   window; no actual-game or earlier search position may cross that boundary. */
static i16 rep_floor;
static i16 rep_game = 1;
static i16 rep_prev_game[MAX_G_SIGS], rep_prev_path[MAX_REP_PATH];
static void rep_reset(void) {
    rep_n = 0; rep_floor = 0; rep_game = 1;
}

/* A bucket uses six signature bits and the game-history parity. Walk
   each bucket newest first, and confirm the entire signature on a hit. */
static void rep_prepare_game_buckets(void) {
    i8 heads[128], links[MAX_G_SIGS];
    i16 i;
    memset(heads, -1, sizeof heads);
    for (i = 0; i < g_sigs_n; ++i) {
        i16 bucket = ((u8)g_sigs[i] & 126) | (i & 1);
        i16 j = heads[bucket];
        links[i] = (i8)j;
        heads[bucket] = (i8)i;
        while (j >= 0 && g_sigs[j] != g_sigs[i])
            j = links[j];
        rep_prev_game[i] = j;
    }
}

/* The played history is fixed across all depths and aspiration retries. */
static void rep_prepare_game(void) {
    i16 i, j;
    if (g_sigs_n >= 16) {
        rep_prepare_game_buckets();
        return;
    }
    for (i = 0; i < g_sigs_n; ++i) {
        rep_prev_game[i] = -1;
        for (j = i - 2; j >= 0; j -= 2)
            if (g_sigs[j] == g_sigs[i]) { rep_prev_game[i] = j; break; }
    }
}
#ifndef NO_UPCOMING_REPETITION
static i16 rep_prev(i16 index) {
    return index < g_sigs_n ? rep_prev_game[index] : rep_prev_path[index - g_sigs_n];
}
#endif
static Sig rep_at(i16 index) {
    return index < g_sigs_n ? g_sigs[index] : rep_path[index - g_sigs_n];
}
static i16 rep_begin(i16 half, i16 current) {
    i16 first = current - half;
    i16 floor = rep_game ? 0 : g_sigs_n + rep_floor;
    return first > floor ? first : floor;
}
static i16 rep_enter(Pos *p, i16 half, i16 ply) {
    i16 previous = -1;
    /* The closest position with the same side to move is two plies back. */
    if (half >= 2) {
        i16 current = g_sigs_n + rep_n, first = rep_begin(half, current);
        i16 i, count = 0;
        for (i = current - 2; i >= first; i -= 2) {
            PCOUNT(c_rep_scan);
            if (rep_at(i) == p->sig) {
                if (i > current - ply || ++count == 2) return 1;
                previous = i;
            }
        }
    }
    rep_prev_path[rep_n] = previous;
    rep_path[rep_n++] = p->sig;
    return 0;
}
static i16 rep_upcoming(Pos *p, i16 half, i16 ply) {
#ifndef NO_UPCOMING_REPETITION
    i16 current = g_sigs_n + rep_n - 1, first, i;
    /* A single earlier occurrence strictly after the search root closes a
       search cycle. At/before root require two earlier occurrences instead.
       g_sigs includes the current root in normal XBoard play. */
    first = rep_begin(half, current);
    for (i = current - 3; i >= first; i -= 2) {
        PCOUNT(c_rep_upscan);
        if (i > current - ply || rep_prev(i) >= first) {
            PCOUNT(c_rep_lookup);
            if (repetition_move(p, rep_at(i))) return 1;
        }
    }

#else
    (void)p; (void)half; (void)ply;
#endif
    return 0;
}

/* Any legal move for the side to move? Only the fifty-move rule needs this:
   checkmate outranks the draw (FIDE 9.6.2), so a checked position at the limit
   must show an evasion before it may score 0. Uses the ply's move row, which
   the caller has not staged yet. */
static i16 any_legal(Pos *p, i16 ply) {
    u16 *list = movebuf[ply];
    i16 n = gen_moves(p, list), us = p->side, i;
    for (i = 0; i < n; ++i) {
        Undo u;
        do_make(p, list[i], &u);
        if (!is_attacked(p, p->ks[us], p->side)) {
            undo_move(p, list[i], &u);
            return 1;
        }
        undo_move(p, list[i], &u);
    }
    return 0;
}


/* principal-variation lines for the `post` search-info output (CECP §10).
   pv[ply][0..pv_len[ply]-1] is the best line from ply, in move encoding. */
static u16 pv[MAXPLY + 1][MAXPLY];
static i16 pv_len[MAXPLY + 1];

static u16 killers[MAXPLY][2];          /* two killer moves per ply (quiet only) */

i16 qhist[2][6][64];   /* quiet-history: side, piece-type-1, to-square-compact */
#if defined(__WATCOMC__) && defined(__I86__)
i8 _far reply_history[2][64][64];
#else
i8 reply_history[2][64][64];
#endif

/* counter/follow-up ordering: the quiet reply that last cut off a move.
   `counter_move` is keyed by the opponent's last move, `follow_move` by our own
   move two plies back. path_move/path_pc hold the move that led to each ply of
   the current search path, which is how a node finds both slots. */
u16 counter_move[64][12];
u16 follow_move[64][12];
static u16 path_move[MAXPLY];
static i16 path_pc[MAXPLY];

#define RFP_PAWN_CORRECTION_MAX 32
#if defined(__WATCOMC__) && defined(__I86__)
static u8 _far rfp_pawn_correction[2][256];
#else
static u8 rfp_pawn_correction[2][256];
#endif

/* A new game/position must not inherit search history from earlier games. */
void search_clear_ordering(void) {
    memset(killers, 0, sizeof killers);
    memset(qhist, 0, sizeof qhist);
    memset(reply_history, 0, sizeof reply_history);
    memset(counter_move, 0, sizeof counter_move);
    memset(follow_move, 0, sizeof follow_move);
    memset(rfp_pawn_correction, 0, sizeof rfp_pawn_correction);
}

#if defined(__WATCOMC__) && QH_MAX == 512
/* The signed word product in DX:AX is at most 512 * 512 in magnitude.
   Bias negative products by 511 to round the nine-bit shift toward zero.
   The shifted value fits in a word, so taking bits 8..23 leaves one SAR. */
static i16 qhist_decay(i16 previous, i16 weight);
#pragma aux qhist_decay = \
    "imul dx" \
    "mov cx,dx" \
    "shl cx,1" \
    "sbb cx,cx" \
    "and cx,511" \
    "add ax,cx" \
    "adc dx,0" \
    "mov al,ah" \
    "mov ah,dl" \
    "sar ax,1" \
    parm [ax] [dx] value [ax] modify exact [ax cx dx]
#else
static i16 qhist_decay(i16 previous, i16 weight) {
    return (i16)((i32)previous * weight / QH_MAX);
}
#endif

#if defined(__WATCOMC__) && !defined(__386__) && REPLY_HIST_MAX == 64
/* Bias negative products for C's rounding. A two-bit left shift puts
   the quotient's low byte in AH for the final byte subtraction. */
static i8 reply_history_update(i8 previous, i8 delta, i8 weight);
#pragma aux reply_history_update = \
    "add bl,al" \
    "imul dl" \
    "cwd" \
    "and dx,63" \
    "add ax,dx" \
    "shl ax,1" \
    "shl ax,1" \
    "sub bl,ah" \
    parm [al] [bl] [dl] value [bl] modify exact [ax bx dx]
#else
static i8 reply_history_update(i8 previous, i8 delta, i8 weight) {
    return (i8)(previous + delta - previous * weight / REPLY_HIST_MAX);
}
#endif

/* The history update clamps depth squared to QH_MAX. The table covers
   depths before saturation at 23 with the default history range. */
#if QH_MAX == 512
static const i16 qhist_depth_weight[23] = {
    0, 1, 4, 9, 16, 25, 36, 49, 64, 81, 100, 121,
    144, 169, 196, 225, 256, 289, 324, 361, 400, 441, 484
};
#define QH_DEPTH_WEIGHT(d) ((d) < 23 ? qhist_depth_weight[d] : QH_MAX)
#else
#define QH_DEPTH_WEIGHT(d) ((d) * (d) < QH_MAX ? (d) * (d) : QH_MAX)
#endif

/* A negative depth penalizes a failed quiet. Scale the magnitude once
   for each history, then apply the same sign to both updates. */
static void qhist_update(i16 side, i16 pc, u16 m, i16 signed_depth, i16 previous_to) {
    i16 to = (m >> 6) & 0x3F;
#if defined(__WATCOMC__) && defined(__I86__)
    /* White codes 1..6 and black codes 9..14 fill twelve history rows.
       Remove the gap before addressing the whole near array by bytes. */
    u16 row = (u16)(pc - 1 - (side << 1));
    i16 __near *h = (i16 __near *)((u8 __near *)&qhist + (row << 7) + (to << 1));
#else
    i16 *h = &qhist[side][TY(pc) - 1][to];
#endif
    i16 v = *h;
    i16 depth = signed_depth < 0 ? -signed_depth : signed_depth;
    i16 weight = QH_DEPTH_WEIGHT(depth);
    i16 delta = signed_depth < 0 ? -weight : weight;
    *h = (i16)(v + delta - qhist_decay(v, weight));
    /* A sub-scale update rounds to zero in the byte history. */
    if (previous_to >= 0 && weight >= REPLY_HIST_SCALE) {
        i8 *reply = &reply_history[side][previous_to][to];
        weight = (i16)((u16)weight / REPLY_HIST_SCALE);
        if (weight > REPLY_HIST_MAX) weight = REPLY_HIST_MAX;
        delta = signed_depth < 0 ? -weight : weight;
        *reply = reply_history_update(*reply, (i8)delta, (i8)weight);
    }
}

#define MAX_QDEPTH 8    /* longest capture chain past the search leaf; guards against
                           qsearch explosions (deep recapture lines) */

/* reverse futility pruning: a non-PV node whose static eval already beats
   beta by more than a depth-scaled margin returns a lower bound without
   searching - even a move that loses the whole margin keeps the score above
   beta. RFP_MARGIN is the centipawn slack per ply (the deeper the node, the
   wider the margin it needs to be "safe"). There is no depth cap. */

/* Shallow non-PV SEE pruning. Allow more material loss as depth grows:
   quiets: -80 * depth; captures: -20 * depth^2, in material centipawns.
   Constant rows avoid multiplication in the move loop. Preserve the first
   searched move, evasions, checking moves, special moves and mate searches. */
#define PVS_SEE_DEPTH 4
#ifdef TUNE
static i16 pvs_see_threshold[2][PVS_SEE_DEPTH + 1];
#else
static const i16 pvs_see_threshold[2][PVS_SEE_DEPTH + 1] = {
    { 0, -SEE_QUIET_MARGIN, -2*SEE_QUIET_MARGIN,
      -3*SEE_QUIET_MARGIN, -4*SEE_QUIET_MARGIN },
    { 0, -SEE_CAPTURE_MARGIN, -4*SEE_CAPTURE_MARGIN,
      -9*SEE_CAPTURE_MARGIN, -16*SEE_CAPTURE_MARGIN }
};
#endif
#ifdef SEE_TEST
static i32 st_pvs_tries, st_pvs_prunes, st_pvs_checks_kept;
#endif

/* null-move pruning: NMP_DEPTH is the minimum node depth (2 keeps the null move
   active through most of the tree - a depth-4 bench search uses it, unlike the
   depth-4 gate of the first attempt), NMP_RED the base depth reduction (deeper
   nodes reduce a bit more: + depth/6). At depth 4+ the reduction leaves nd >= 1
   so the probe is a REAL search (a bare qsearch probe only sees the opponent's
   captures and can blunder past a quiet defense - the first attempt measured
   that regressing at bench pos 5); at depth 2-3 the reduction forces nd <= 0,
   where the qsearch probe is the only option and is gated by NMP_MARGIN below. */
#define NMP_DEPTH  2
#define NMP_RED    2
/* NMP_MARGIN: centipawn slack on eval >= beta before probing. The
                            shallow (depth 2-3) probes are bare qsearch and can
                            blunder past a quiet defense (measured regression at
                            bench pos 5), so they must only fire when clearly
                            winning; the slack keeps the bench tree identical to
                            the reference everywhere except pos 4 */

/* A TT capture can skip full depth after a reduced scout clears beta
   by this margin. The TT bounds also have to support the scout. */
#define PROBCUT_DEPTH 5
#define PROBCUT_REDUCTION 3
#define PROBCUT_MARGIN 120

/* late move reduction. Default reduction comes from the log formula
   R = int(0.75 + ln(d)*ln(m)/2) (the Stockfish-shaped log curve), generated
   ONCE at startup by lmr_build() into lmr_tab from Q12 fixed-point ln seeds
   (lmr_ln). Pure integer math - no runtime log(), no floating point - so the
   gcc and 16-bit builds compute IDENTICAL tables bit-for-bit (the old
   compile-time table was Python-generated from the same formula; the fixed-
   point generator reproduces it exactly, so the bench tree is unchanged).
   d = node depth, m = legal moves already searched at this node. The minimum
   reduced child depth of 1 prevents reductions at node depths 1 and 2. LMR_MOVES 4
   protects the TT move and both killers (typically the first 1-3 searched);
   quiet-only (captures/promos/EP/castle keep full depth). PV nodes are reduced
   too, one ply less than the table's cut-node value (a slot worth only 1 ply is
   not reduced at all); the root is exempt, because any root move can become the
   best move and a reduced scout that fails low there is never re-verified. */
#define LMR_MOVES 4
#define LMR_TD    32    /* lmr_tab rows: node depth 0..31 (row 31 saturates) */
#define LMR_TM    64    /* lmr_tab cols: moves already searched 0..63 (col 63 saturates) */

/* late move pruning: at a shallow non-PV node the quiet tail of the move list
   is skipped without searching it. Ordering already puts the TT move, both
   killers, the counter move, the follow-up move and the high-history quiets
   ahead of that tail, and LMR only ever searches a late quiet at depth 1 -
   which for this search is a qsearch probe (depth 1 goes straight to qsearch
   at depth 0). This removes that probe and the whole node behind it.
   Gates mirror LMR (ordinary quiet only, non-PV, not in check) plus two:
     - a quiet that gives check is never pruned. The probe tests attacks
       with the piece temporarily moved on the board;
     - mate-score windows are left alone (the SEE gate's guard), so a node that
       has already resolved to a mate score is never cut short.
   lmp_moves[d] is the number of legal moves searched at node depth d before
   the tail is pruned; 0 disables the gate at that depth. A pruned move still
   counts in move_count, so the LMR table behind it sees the same move numbers
   it would have seen anyway. */
#define LMP_DEPTH 3
static const u8 lmp_moves[LMP_DEPTH + 1] = { 0, 6, 7, 20 };

/* An ordinary move can uncover a ray from its source or attack from its
   destination. The geometry deliberately ignores intervening pieces. */
static const u8 direct_check[16] = {
    0, KING_WHITE_PAWN, KING_KNIGHT, KING_DIAGONAL, KING_STRAIGHT,
    KING_DIAGONAL | KING_STRAIGHT, KING_ADJACENT, 0,
    0, KING_BLACK_PAWN, KING_KNIGHT, KING_DIAGONAL, KING_STRAIGHT,
    KING_DIAGONAL | KING_STRAIGHT, KING_ADJACENT, 0
};
#define MAY_GIVE_CHECK(from, to, pc, king) \
    ((king_line[(u8)((from) - (king))] & KING_RAY) || \
     (king_line[(u8)((to) - (king))] & direct_check[(pc)]))

/* Decode compact move squares for the geometry tests without per-square shifts. */
static const u8 check_square[64] = {
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
    0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
    0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27,
    0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37,
    0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47,
    0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57,
    0x60, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67,
    0x70, 0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x77
};
#define CHECK_FROM(move) check_square[(move) & 0x3F]
#define CHECK_TO(move) check_square[((move) >> 6) & 0x3F]

#if defined(__WATCOMC__) && defined(__I86__) && defined(__LARGE__) && \
    !defined(NO_ASM_KING_RAY)
#define ASM_KING_RAY 1
/* Keep the byte offset and stride in registers while scanning the word board. */
static i16 king_ray_scan_asm(const i16 *board, i16 king, i16 stride, i16 by);
#pragma aux king_ray_scan_asm = \
    "mov es,dx" \
    "shl si,1" \
    "king_ray_step:" \
    "add si,di" \
    "test si,0110h" \
    "jnz king_ray_miss" \
    "mov ax,es:[bx+si]" \
    "or ax,ax" \
    "jz king_ray_step" \
    "shl cx,1" \
    "shl cx,1" \
    "shl cx,1" \
    "xor ax,cx" \
    "and ax,0fh" \
    "cmp ax,5" \
    "je king_ray_hit" \
    "cmp ax,3" \
    "jb king_ray_miss" \
    "cmp ax,4" \
    "ja king_ray_miss" \
    "test di,di" \
    "jns king_ray_positive" \
    "neg di" \
    "king_ray_positive:" \
    "cmp di,2" \
    "je king_ray_straight" \
    "cmp di,32" \
    "je king_ray_straight" \
    "cmp ax,3" \
    "jmp king_ray_result" \
    "king_ray_straight:" \
    "cmp ax,4" \
    "king_ray_result:" \
    "jne king_ray_miss" \
    "king_ray_hit:" \
    "mov ax,1" \
    "jmp king_ray_done" \
    "king_ray_miss:" \
    "xor ax,ax" \
    "king_ray_done:" \
    parm [bx dx] [si] [di] [cx] value [ax] modify exact [ax cx si di es]
#endif

/* With the king initially safe, an ordinary non-king move can only expose
   an attack along the ray through its source square. */
static i16 king_ray_attacked(Pos *p, i16 king, i16 stride, i16 by) {
    /* Diagnostic FENs can omit the king. Keep the general detector there. */
    if (king & 0x88) return is_attacked(p, king, by);
#ifdef ASM_KING_RAY
    return king_ray_scan_asm(p->board, king, stride, by);
#else
    {
        const u8 *board_bytes = (const u8 *)&p->board;
        i16 offset;
        for (offset = 2 * king + stride; !(offset & 0x110); offset += stride) {
            i16 pc = *(const i16 *)(board_bytes + offset);
            if (pc) {
                i16 slider = (stride == 2 || stride == -2 || stride == 32 || stride == -32) ? 4 : 3;
                return CO(pc) == (by << 3) && (TY(pc) == 5 || TY(pc) == slider);
            }
        }
        return 0;
    }
#endif
}

/* Both kings enter this probe out of check.
   Return -1 for illegal, 0 for a legal non-check, or 1 for check. */
static i16 pruning_probe(Pos *p, u16 m, i16 pc, i16 captured) {
    i16 from = mfrom(m), to = mto(m), us = p->side, them = us ^ 1;
    i16 king = p->ks[us], target = p->ks[them], king_move = TY(pc) == 6;
    i16 stride = king_ray_stride[(u8)(from - king)];
    i16 legal = !king_move && !stride;
    i16 can_check = MAY_GIVE_CHECK(from, to, pc, target);
    i16 result = -1;
    if (legal && !can_check) return 0;
    p->board[from] = EMPTY;
    p->board[to] = pc;
    if (legal || !(king_move ? is_attacked(p, to, them) :
                               king_ray_attacked(p, king, stride, them))) {
        result = 0;
        if (can_check) {
            /* The attack detector reads the attacking side's king square. */
            if (king_move) p->ks[us] = to;
            result = is_attacked(p, target, us);
            if (king_move) p->ks[us] = king;
        }
    }
    p->board[from] = pc;
    p->board[to] = captured;
    return result;
}

/* aspiration windows: from depth >= 2 the root search confines itself to a
   window of +-ASP_DELTA cp around the previous depth's score. A fail (the
   search result lands at or outside the window - with fail-soft that means
   the true value is outside) widens the window by doubling delta and re-searches.
   A window that contains any root move's exact value must contain the exact
   root value (the argmax), so an in-window result is always exact - the
   fallback re-searches are just wasted nodes. Mate scores never aspirate (the
   full window preserves the exact mate line) and the >4096 cap forces the full
   window so the loop terminates without i16 delta overflow. */

static u8 lmr_tab[LMR_TD][LMR_TM];

/* Q12 fixed-point ln(n) for n = 0..63 (0 for n < 2): round(ln(n) * 4096),
   max 16970 (fits u16). Same seed data the old Python-generated table used. */
static const u16 lmr_ln[64] = {
    0, 0, 2839, 4500, 5678, 6592, 7339, 7970,
    8517, 9000, 9431, 9822, 10178, 10506, 10810, 11092,
    11357, 11605, 11839, 12060, 12271, 12470, 12661, 12843,
    13017, 13185, 13345, 13500, 13649, 13792, 13931, 14066,
    14196, 14322, 14444, 14563, 14678, 14790, 14900, 15006,
    15110, 15211, 15309, 15406, 15500, 15592, 15682, 15770,
    15856, 15941, 16024, 16105, 16184, 16262, 16339, 16414,
    16488, 16560, 16632, 16702, 16770, 16838, 16905, 16970
};

/* Fill tables outside search using i32 integer math. Default LMR is exactly
   int(0.75 + ln(d)*ln(m)/2); Q8 base/scale supply finer SPSA steps. Shipping
   builds call once at startup; tuning builds also refresh on option changes.
   Deterministic on gcc AND the 16-bit build. */
void lmr_build(void) {
    i32 d, m;
#ifdef TUNE
    for (d = 0; d <= PVS_SEE_DEPTH; ++d) {
        pvs_see_threshold[0][d] = (i16)(-SEE_QUIET_MARGIN * d);
        pvs_see_threshold[1][d] = (i16)(-SEE_CAPTURE_MARGIN * d * d);
    }
#endif
    for (d = 0; d < LMR_TD; d++)
        for (m = 0; m < LMR_TM; m++) {
            /* Keep the original cheap startup expression when scale=0.5.
               The fixed release defaults fold this branch at compile time. */
            if (LMR_SCALE_Q8 == 128) {
                i32 v = ((i32)LMR_BASE_Q8 << 16)
                      + (((i32)lmr_ln[d] * lmr_ln[m]) >> 1);
                lmr_tab[d][m] = (u8)(v >> 24);
            } else {
                /* Exact Q24 result without overflowing product * Q8 scale.
                   Max product=16970^2; scale<=192 and base<=384 fit i32. */
                i32 product = (i32)lmr_ln[d] * lmr_ln[m];
                i32 v = ((i32)LMR_BASE_Q8 << 16)
                      + (product >> 8) * LMR_SCALE_Q8
                      + (((product & 255) * LMR_SCALE_Q8) >> 8);
                lmr_tab[d][m] = (u8)(v >> 24);
            }
        }
}

/* Search from the mover's back rank for a knight, bishop, rook or queen.
   Null-move pruning skips king-and-pawn endings, where zugzwang is common. */
static i16 has_np_material(Pos *p) {
    i16 sq = 0, side = p->side;
    i16 knight = side ? BN : WN, back_rank = side ? 0x70 : 0;
    for (; sq < 128; sq += (sq & 7) == 7 ? 9 : 1) {
        i16 pc = p->board[sq ^ back_rank];
        if ((u16)(pc - knight) <= 3) return 1;
    }
    return 0;
}

/* root move list + scores, reused across iterative-deepening iterations */
static u16 root_m[256];
static Score root_score[256];
static i16 root_n;
static i32 root_attempt_start, root_move_start, root_best_effort;

/* Sort by the last search's scores, retaining the previous order on ties. */
static void sort_root(void) {
    i16 i;
    for (i = 1; i < root_n; i++) {
        i16 j = i;
        Score score = root_score[i];
        u16 move;
        if (score <= root_score[i - 1]) continue;
        move = root_m[i];
        do {
            root_m[j] = root_m[j - 1];
            root_score[j] = root_score[j - 1];
            --j;
        } while (j > 0 && score > root_score[j - 1]);
        root_m[j] = move;
        root_score[j] = score;
    }
}

/* ------------------------------------------------------------------ */
/* alpha-beta search                                                  */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* quiescence search                                                  */
/* ------------------------------------------------------------------ */

/* Stand-pat alpha-beta over captures only, ordered by MVV-LVA (reuses the staged
   generator in caps-only mode). Called at every alpha-beta horizon (depth 0) so the
   eval is stable and material wins/losses don't hide behind the horizon.
   If the side to move is in check, stand-pat is invalid: generate ALL legal moves
   (full staged generator) to find evasions, and score a mate properly.
   Returns the score from the side-to-move's point of view (negamax). */
static Score qsearch(Pos *p, Score alpha, Score beta, i16 ply, i16 half, i16 qd,
                     i16 check_possible) {
    MGen mg;
    u16 m;
    i16 us, in_check, legal = 0;
    Score best;

    PCOUNT(c_qnodes);
    nodes_search++;
#if defined(VCLOCK) || defined(TIME_TEST)
    vtotal_nodes++;                  /* virtual-time budget; TIME_TEST fake clock */
#endif
    /* 16-bit build: the real clock is the only clock. Compare cheap 1.193 MHz
       counts, so the deadline is checked on every node; the ms fallback (huge
       limits) keeps the old 64-node poll. */
#if defined(__WATCOMC__) && !defined(TIME_TEST)
    if (hard_deadline_counts) {
        if ((i32)(timing_search_counts() - hard_deadline_counts) >= 0)
            stop_now = 1;
    } else if (deadline > 0 && (nodes_search & 63) == 0 &&
               search_clock() >= deadline) {
        stop_now = 1;
    }
#else
    /* Native builds poll the host clock every REAL_POLL_MASK+1 nodes; see the
       definition above. Virtual mode never consults the host clock. */
    if (!vtime_mode && (nodes_search & REAL_POLL_MASK) == 0 &&
        deadline > 0 && search_clock() >= deadline)
        stop_now = 1;
    if (vtime_mode && vclock_budget_hit())
        stop_now = 1;
#endif
    if (node_cap && nodes_search >= node_cap) stop_now = 1;
    pv_len[ply] = 0;                             /* qsearch is a leaf: no continuation
                                                    (cleared before the early returns so a
                                                    direct child can't copy stale lines) */
    if (stop_now) return evaluate(p);
    if (qd <= 0) return evaluate(p);             /* ply budget spent: static eval */
    if (ply >= MAXPLY - 4) return evaluate(p);   /* stay clear of movebuf aux rows */
    if (half >= MAX_HALF) {
        /* Fifty-move draw, unless the position is checkmate: mate ends the
           game even at the limit (FIDE 9.6.2), so a checked node needs a legal
           evasion before it may score 0. Not in check: the draw stands, and a
           stalemate is a draw too. */
        if (!check_possible || !is_attacked(p, p->ks[p->side], p->side ^ 1) ||
            any_legal(p, ply))
            return 0;
        return -(MATE - ply);
    }
    /* No repetition check here: captures (every non-evasion move) reset the
       halfmove clock, and the horizon position itself is checked in alphabeta
       before this call, which also carries the draw floor into the return. */
    us = p->side;
    in_check = check_possible && is_attacked(p, p->ks[us], us ^ 1);
    if (!in_check) {
        Score stand = qd < MAX_QDEPTH && nnue_active && nnue_enabled
                     ? tt_recursive_qeval(p) : evaluate(p);
        /* Return the fail-soft cutoff before initializing the move-loop best. */
        if (stand >= beta) return stand;
        best = stand > -INF ? stand : -INF;
        if (stand > alpha) alpha = stand;

        mg.list = movebuf[ply];
        mg.n = gen_caps(p, mg.list);
        mg.idx = 0;
    } else {
        best = -INF;
        mgen_init_evasions(&mg, ply);
    }

    /* With no TT move or killers, the picker only returns moves generated
       for this side. Outside check they are all captures or promotions. */
    while ((m = in_check ? next_move(p, &mg) : next_qcapture(p, &mg)) != 0) {
        Undo u;
        i16 from, pc, pt, illegal, child_half, child_check_possible = 1;
        Score score;
        if (stop_now) break;                     /* abort: stop trying moves at this node */
        from = mfrom(m);
        pc = p->board[from];
        pt = TY(pc);
#ifndef NO_SEE_PRUNING
        /* SEE already passes specials and king moves. For other movers,
           pawn through queen types are ordered by material value. */
        if (!in_check && pt != 6 && mfl(m) == 0) {
            i16 to = mto(m), cap = p->board[to], victim = TY(cap);
            if ((victim < pt || victim >= 6) &&
                !see_ge_ordinary(p, 0, from, to, pc, cap)) continue;
        }
#endif
        do_make_mover(p, m, from, pc, &u);
        if (in_check || pt == 6 || (m & 0xF000U) == ((u16)MF_EP << 12))
            illegal = is_attacked(p, p->ks[us], us ^ 1);
        else {
            i16 king = p->ks[us], stride = king_ray_stride[(u8)(from - king)];
            illegal = stride && king_ray_attacked(p, king, stride, us ^ 1);
        }
        if (illegal) {
            undo_move(p, m, &u);
            continue;
        }
        legal = 1;
        child_half = in_check && pt != 1 && u.cap == EMPTY ? half + 1 : 0;
        /* The opposing king was safe at this node. Special moves still
           require the full test because more than two squares can change. */
        if (qd > 1 && ply < MAXPLY - 5 && mfl(m) == 0) {
            i16 king = p->ks[us ^ 1];
            child_check_possible = MAY_GIVE_CHECK(from, CHECK_TO(m), pc, king);
        }
        score = -qsearch(p, -beta, -alpha, ply + 1, child_half, qd - 1,
                         child_check_possible);
        undo_move(p, m, &u);
        if (score > best) best = score;      /* fail-soft: track the best move */
        if (score > alpha) {
            alpha = score;
            if (alpha >= beta) break;         /* beta cutoff */
        }
    }

    if (!legal && in_check)
        return -(MATE - ply);                    /* mated in the qsearch */
    return best;                                 /* fail-soft */
}

/* ------------------------------------------------------------------ */
/* alpha-beta search                                                  */
/* ------------------------------------------------------------------ */

/* Expected node types, supplied by the caller rather than inferred from the
   current window. A PV node stays PV even if alpha rises to beta - 1.
   PV first moves and full-window re-searches stay PV; their
   scouts expect a cut. Non-PV children (including null moves) alternate cut
   and all. Reduced probes expect a cut; an unreduced retry restores the
   parent's child expectation. Cut and all currently share every pruning gate. */
typedef enum { NODE_PV, NODE_CUT, NODE_ALL } NodeType;

static i16 singular_extension_active;
static Score alphabeta(Pos *p, i16 depth, Score alpha, Score beta, i16 ply, i16 half,
                      NodeType node_type);

/* Search each legal alternative at reduced depth. The current position
   stays on the repetition path and only its children access the TT. */
static i16 singular_fail_low(Pos *p, u16 excluded, Score target, i16 depth,
                             i16 ply, i16 half) {
    u16 *moves = movebuf[ply];
    i16 side = p->side, count = gen_moves(p, moves), i;
    for (i = 0; i < count; i++) {
        u16 m = moves[i];
        if (m != excluded) {
            Undo u;
            i16 from = mfrom(m), pc = p->board[from];
            Score score = -INF;
            do_make_mover(p, m, from, pc, &u);
            if (!is_attacked(p, p->ks[side], side ^ 1)) {
                i16 child_half = TY(pc) == 1 || u.cap != EMPTY ? 0 : half + 1;
                path_move[ply] = m;
                path_pc[ply] = pc;
                score = -alphabeta(p, depth - 1, -target, 1 - target,
                                   ply + 1, child_half, NODE_CUT);
            }
            undo_move(p, m, &u);
            if (stop_now || score >= target) return 0;
        }
    }
    return 1;
}

/* At ply zero, callers supply root_m/root_score and use NODE_PV. Root moves
   retain the previous pass's order; descendants use the staged move picker.
   The root is always a PV node (all 4 call sites pass NODE_PV), so node_type
   is NODE_PV whenever ply == 0; conditions guarded by node_type != NODE_PV
   therefore also exclude the root without an explicit ply check. */
static Score alphabeta(Pos *p, i16 depth, Score alpha, Score beta, i16 ply, i16 half,
                      NodeType node_type) {
    MGen mg;
    u16 m, ttm = 0, bestmove = 0, singular_move = 0;
    Score best = -INF, original_alpha = alpha;
    i16 us, legal = 0, in_check, move_count = 0, upcoming = 0, root_index = 0;
    NodeType child_type;     /* non-PV child expectation: PV scouts also expect cut */
    TTData tt;

    /* The root already belongs to game history: only its move ordering is set
       up outside the recursive-node path. Node accounting and the limit checks
       are shared - one counted root node and one deadline read per root call
       cost less than the special case, and keep the deadline honest at ply 0. */
    if (!ply) {
        sort_root();
        root_attempt_start = nodes_search;
        root_best_effort = 0;
    }
    pv_len[ply] = 0;                             /* no best line yet at this ply */
    PCOUNT(c_anodes);
    nodes_search++;
#if defined(VCLOCK) || defined(TIME_TEST)
    vtotal_nodes++;                  /* virtual-time budget; TIME_TEST fake clock */
#endif
    /* 16-bit build: the real clock is the only clock. Compare cheap
       1.193 MHz counts, so the deadline is checked on every node; the ms
       fallback (huge limits) keeps the old 64-node poll. */
#if defined(__WATCOMC__) && !defined(TIME_TEST)
    if (hard_deadline_counts) {
        if ((i32)(timing_search_counts() - hard_deadline_counts) >= 0)
            stop_now = 1;
    } else if (deadline > 0 && (nodes_search & 63) == 0 &&
               search_clock() >= deadline) {
        stop_now = 1;
    }
#else
    /* Virtual mode must never consult the host clock for either limit.
       The real poll uses the native stride (REAL_POLL_MASK + 1 nodes). */
    if (!vtime_mode && (nodes_search & REAL_POLL_MASK) == 0 &&
        deadline > 0 && search_clock() >= deadline)
        stop_now = 1;
    if (vtime_mode && vclock_budget_hit())
        stop_now = 1;
#endif
    if (node_cap && nodes_search >= node_cap) stop_now = 1;
    if (stop_now) return best;
    if (ply >= MAXPLY) return evaluate(p);       /* hard depth cap: never index past pv/killers/movebuf */

    /* Repetition check before quiescence so horizon positions are covered
       here instead of in qsearch; the draw floor is carried through the
       quiescence return below. */
    if (ply) {

        if (rep_enter(p, half, ply)) return 0;
        /* An upcoming repeat first compares against three plies back. */
        if (half >= 3 && alpha < 0 && rep_upcoming(p, half, ply)) {
            upcoming = 1; best = 0; alpha = 0;
            if (alpha >= beta) { rep_n--; return 0; }
        }

        /* 50-move rule: 100 half-moves without a pawn move or capture is a
           draw. Checkmate outranks the claim (FIDE 9.6.2): a mated position at
           the limit is still lost, so it needs a legal evasion to draw. */
        if (half >= MAX_HALF) {
            i16 draw = !is_attacked(p, p->ks[p->side], p->side ^ 1) ||
                       any_legal(p, ply);
            rep_n--;
            return draw ? 0 : -(MATE - ply);
        }
    }

    /* Quiescence owns horizon nodes. An upcoming repetition recorded above as
       best = 0 is not visible to qsearch (it searches captures only and cannot
       move into the repeat), so the floor is applied to its return here. */
    if (depth <= 0) {
        u16 last = ply ? path_move[ply - 1] : 0;
        i16 check_possible = 1;
        Score score;
        if (last && mfl(last) == 0 && ply < MAXPLY - 4) {
            i16 king = p->ks[p->side];
            check_possible = MAY_GIVE_CHECK(CHECK_FROM(last), CHECK_TO(last),
                                            path_pc[ply - 1], king);
        }
        score = qsearch(p, alpha, beta, ply, half, MAX_QDEPTH, check_possible);
        if (ply) rep_n--;   /* pop entry pushed by rep_enter above */
        return score > best ? score : best;
    }

    /* Transposition table (non-root only). */
    if (ply) {
        if (tt_probe(p, ply, &tt)) {
            /* A full-key hit means the same position, so the stored move is
               pseudo-legal here; the move loop's own-piece test below still
               rejects a wrongly-owned move from a collided entry. */
            PCOUNT(c_tt_hit);
            ttm = tt.move;
            if (node_type != NODE_PV && tt.depth >= depth && tt.score >= best &&
                rep_prev_path[rep_n - 1] == -1) {
                if (tt.flag == TT_EXACT) { PCOUNT(c_tt_cut); rep_n--; return tt.score; }
                if (tt.flag == TT_LOWER && tt.score >= beta) { PCOUNT(c_tt_cut); rep_n--; return tt.score; }
                if (tt.flag == TT_UPPER && tt.score <= alpha) { PCOUNT(c_tt_cut); rep_n--; return tt.score; }
            }
        }
    }

    /* in-check status of the side to move: a non-king, non-EP move from a
       square NOT on the king's rank/file/diagonal is then always legal (it can
       neither leave a check unresolved nor open a new line), so its legality
       is_attacked test can be skipped. Root and special moves keep the full
       check scan. An ordinary previous move can rule out check by geometry. */
    us = p->side;
    {
        i16 king = p->ks[us];
        u16 last = ply ? path_move[ply - 1] : 0;
        in_check = (!last || mfl(last) != 0 ||
                    MAY_GIVE_CHECK(CHECK_FROM(last), CHECK_TO(last),
                                   path_pc[ply - 1], king)) &&
                   is_attacked(p, king, us ^ 1);
    }
    child_type = node_type == NODE_CUT ? NODE_ALL : NODE_CUT;

    /* Give a principal-variation evasion one full reply ply before
       quiescence. Cap the extension ply so counterchecks cannot keep
       full-width search alive near the stack limit. */
    if (in_check && depth == 1 && node_type == NODE_PV && ply && ply < 12)
        depth = 2;

    /* RFP and NMP both need the static eval, and only at a non-PV, non-check
       node is it trustworthy enough to prune on, so it is computed once here
       and shared by the two stages below. */
    if (!in_check && node_type != NODE_PV) {
        Score eval;
        i16 rfp_margin;
        if (!tt.eval_valid) {
            tt.eval = evaluate(p);
            tt.eval_valid = 1;
            tt_store_eval(p, tt.slot, tt.eval);
        }
        eval = tt.eval;

        /* reverse futility pruning. Skipped while in check (the eval is
           unreliable with the king exposed), at PV nodes (their score becomes a
           true bound). Horizon nodes have already entered qsearch above.
           On a hit, pop this node's rep-path entry (pushed above) before
           returning. */
        rfp_margin = depth * RFP_MARGIN;
        if (eval - rfp_margin >= beta &&
            !(depth >= 2 && depth <= 4 && rep_game && !upcoming &&
              rep_prev_path[rep_n - 1] == -1 &&
              eval - rfp_margin < beta + RFP_PAWN_CORRECTION_MAX &&
              eval - rfp_margin < beta + rfp_pawn_correction[p->side][pawn_structure_byte(p)])) {
            i16 differing_bits = eval ^ beta;
            /* Common bits contribute twice to the sum. Arithmetic shift
               gives its floor midpoint without overflowing a word. */
            Score midpoint = (eval & beta) + (differing_bits >> 1);
            rep_n--;
            /* Round odd negative sums toward zero, as signed division does. */
            if (midpoint < 0) midpoint += differing_bits & 1;
            return midpoint;
        }

        /* null-move pruning: when the static eval already beats beta, the
           opponent's best reply to a "pass" is searched at a reduced depth; if
           even that fails high the position is winning enough to return the
           null score as a cutoff. Non-PV only, skipped in check (a pass cannot
           resolve a check) and when the side to move holds no non-pawn material
           (zugzwang-prone endings). On a hit, pop this node's rep-path entry.

           No 50-move guard: a pass at halfmove clock 99 lands the null child on
           100, where its own draw branch returns exactly 0 (the pass moves no
           piece, so the child can never be in check). That 0 is a valid lower
           bound whenever the side to move has any legal quiet move, which is
           what the null-move lower bound already assumes; only a node whose
           every legal move is a pawn move or capture can see it as too high,
           and at a non-PV node with beta <= 0. The bench tree cannot change
           either way (its clocks are 0-7); in the rare endgame where the guard
           fired it only cost nodes (KRvK at clock 95, depth 6: 5,472 -> 5,315
           with it removed). See artifacts/nmp-rule50-2026-11-11/REPORT.md. */
        if (depth >= NMP_DEPTH) {
            if (eval >= beta + NMP_MARGIN && has_np_material(p)) {
                i16 R = NMP_RED + depth / 6;
                i16 nd = depth - 1 - R;         /* the null move spends a ply */
                Score sc;
                i16 saved_floor = rep_floor, saved_game = rep_game;
                i16 saved_ep;
                rep_floor = rep_n; rep_game = 0;
                path_move[ply] = 0;             /* the null move has no counter slot */
                saved_ep = nm_make(p);
                sc = -alphabeta(p, nd, -beta, -beta + 1, ply + 1, half + 1, child_type);
                nm_undo(p, saved_ep);
                rep_floor = saved_floor; rep_game = saved_game;
                if (sc >= beta && !stop_now) {
                    rep_n--;
                    return sc;
                }
            }
        }
    }

    /* Verify the TT move against the other legal moves before adding one
       ply. A line may receive this extension at most once. */
    if (node_type == NODE_PV && ply && ply < 7 && depth >= 6 && !in_check &&
        !singular_extension_active && ttm && tt.depth >= depth - 2 &&
        (tt.flag == TT_EXACT || tt.flag == TT_LOWER) &&
        tt.score > alpha && tt.score > -MATE + MAXPLY && tt.score < MATE - MAXPLY &&
        !upcoming && rep_prev_path[rep_n - 1] == -1) {
        Score target = tt.score - 36 - 2 * depth;
        if (singular_fail_low(p, ttm, target, depth / 2, ply, half))
            singular_move = ttm;
        if (stop_now) { rep_n--; return best; }
    }

    /* Find a first move before the deeper PV search when the TT has no hint.
       The shallow search enters this ply itself, so temporarily pop its path. */
    if (ply && ply < 8 && depth >= 5 && node_type == NODE_PV &&
        !in_check && !ttm && !upcoming && rep_prev_path[rep_n - 1] == -1) {
        rep_n--;
        (void)alphabeta(p, 2, alpha, beta, ply, half, NODE_PV);
        ttm = pv_len[ply] ? pv[ply][0] : 0;
        pv_len[ply] = 0;
        if (stop_now) return best;
        if (rep_enter(p, half, ply)) return 0;
    }

    if (ply) {
        u16 pm  = path_move[ply - 1];            /* the move that led here */
        u16 pm2 = (ply >= 2) ? path_move[ply - 2] : 0;   /* our move before it */
        mgen_init(&mg, ply, killers[ply][0], killers[ply][1], ttm,
                  pm  ? counter_move[(pm >> 6) & 0x3F][CMI(path_pc[ply - 1])] : 0,
                  pm2 ? follow_move[(pm2 >> 6) & 0x3F][CMI(path_pc[ply - 2])] : 0);
        if (pm) mg.previous_to = (pm >> 6) & 0x3F;
        mg.defer_losing = node_type == NODE_CUT && !in_check && depth >= 2 &&
                          (mg.k0 || mg.k1);
    }

    {
        i16 first = 1;                     /* PVS: first legal move gets the full window */
        i16 prune_late = !in_check && node_type != NODE_PV &&
                         depth <= PVS_SEE_DEPTH && beta < MATE - MAXPLY;
        i16 lmp_after = prune_late && depth <= LMP_DEPTH ? lmp_moves[depth] : 0;
        while ((m = ply ? next_move(p, &mg) :
                    (root_index < root_n ? root_m[root_index++] : 0)) != 0) {
            Undo u;
            i16 from, pc, child_half, legal_move = 0;
            u16 flags;
            Score score, alpha0 = alpha;         /* window this move is searched against */
            if (stop_now) break;                 /* abort: stop trying moves at this node */
            from = mfrom(m);
            pc = p->board[from];
            /* Generated moves and validated killers already have an owned mover. */
            if (m == ttm && (!pc || CO(pc) != (us ? 8 : 0))) continue;
            flags = m & 0xF000U;
            /* Late-move pruning takes precedence over SEE at its eligible
               depths. The depth-one deficit can lower the move threshold. */
            if (prune_late && !first && best > -MATE + MAXPLY && flags == 0) {
                i16 to = mto(m), captured = p->board[to];
                if (captured == EMPTY && lmp_after &&
                    (move_count >= lmp_after ||
                     (depth == 1 && move_count >= 2 && tt.eval <= alpha - 180))) {
                    i16 probe = pruning_probe(p, m, pc, EMPTY);
                    PCOUNT(c_lmp_probe);
                    if (probe <= 0) {
                        if (probe == 0) {
                            move_count++;
                            PCOUNT(c_lmp);
                        }
                        continue;
                    }
                    legal_move = 1;
                } else if (TY(pc) != 6) {
#ifdef SEE_TEST
                    ++st_pvs_tries;
#endif
                    /* At the frontier, let a quiet killer reach quiescence
                       even if its static exchange would lose material. */
                    if (!(depth == 1 && captured == EMPTY && (m == mg.k0 || m == mg.k1)) &&
                        !see_ge_ordinary(p, pvs_see_threshold[captured != EMPTY][depth],
                                         from, to, pc, captured)) {
                        i16 probe = pruning_probe(p, m, pc, captured);
                        PCOUNT(c_see_probe);
                        if (probe <= 0) {
#ifdef SEE_TEST
                            if (probe == 0) ++st_pvs_prunes;
#endif
                            continue;
                        }
#ifdef SEE_TEST
                        ++st_pvs_checks_kept;
#endif
                        legal_move = 1;
                    }
                }
            }
            path_move[ply] = m; path_pc[ply] = pc;   /* recorded for the child's
                                                        counter-move lookup */
            do_make_mover(p, m, from, pc, &u);
            if (!legal_move) {
                i16 king = p->ks[us];
                if (in_check || TY(pc) == 6 || flags == ((u16)MF_EP << 12))
                    legal_move = !is_attacked(p, king, us ^ 1);
                else {
                    i16 stride = king_ray_stride[(u8)(from - king)];
                    legal_move = !stride || !king_ray_attacked(p, king, stride, us ^ 1);
                }
            }
            if (legal_move) {
                i16 history_depth = depth;
                legal = 1;
                move_count++;
                /* En passant already resets the clock as a pawn move. */
                child_half = (TY(pc) == 1 || u.cap != EMPTY) ? 0 : half + 1;
                if (!ply) root_move_start = nodes_search;
                if (first) {
                    /* Check a promising TT capture at a higher bound first.
                       The current TT entry keeps its original search depth. */
                    if (depth >= PROBCUT_DEPTH && node_type == NODE_CUT && !in_check &&
                        m == ttm && flags == 0 && u.cap != EMPTY &&
                        tt.depth >= depth - PROBCUT_REDUCTION &&
                        (tt.flag == TT_EXACT || tt.flag == TT_LOWER) &&
                        beta > -MATE + MAXPLY && beta < MATE - MAXPLY - PROBCUT_MARGIN &&
                        tt.score >= beta + PROBCUT_MARGIN && tt.score < MATE - MAXPLY &&
                        rep_prev_path[rep_n - 1] == -1) {
                        Score raised_beta = beta + PROBCUT_MARGIN;
                        score = -alphabeta(p, depth - 1 - PROBCUT_REDUCTION,
                                           -raised_beta, 1 - raised_beta,
                                           ply + 1, child_half, child_type);
                        if (stop_now || (score >= raised_beta && score < MATE - MAXPLY)) {
                            undo_move(p, m, &u);
                            rep_n--;
                            return stop_now ? best : score - PROBCUT_MARGIN;
                        }
                    }
                    /* First move: keep PV, or alternate cut/all. */
                    first = 0;
                    if (m == singular_move) {
                        singular_extension_active = 1;
                        score = -alphabeta(p, depth, -beta, -alpha, ply + 1, child_half, NODE_PV);
                        singular_extension_active = 0;
                    } else {
                        score = -alphabeta(p, depth - 1, -beta, -alpha, ply + 1, child_half,
                                           node_type == NODE_PV ? NODE_PV : child_type);
                    }
                } else {
                    /* PVS: zero-window search; re-search full window only if it beats alpha.
                       score < beta avoids a wasted re-search on an already-proven cutoff.
                       LMR: a late quiet move is searched at a reduced depth from lmr_tab
                       (never below depth 1 - a qsearch probe on a quiet move only sees
                       captures and can miss quiet defenses). A PV node's score has to be
                       exact for the parent's line too, so it takes one ply less reduction
                       than a cut node at the same table slot, and a slot worth a single
                       ply is left unreduced (the guard: without it R - 1 would pass 0 and
                       then -1, a no-op today because `new_depth < depth - 1` below decides
                       whether a reduction happened, but an extension on the shallow rows if
                       that test ever changes). The root stays out of it: every root move is
                       a candidate best move, and a reduced root scout that fails low is
                       never re-searched, which measured -3.9 Elo when it was allowed
                       (artifacts/pv-lmr-2026-11-11/REPORT.md). A reduced search that beats
                       alpha is re-searched at full depth. */
                    i16 new_depth = depth - 1;
                    /* At depths 1-2, the depth-1 floor rules out a reduced probe. */
                    if (move_count >= LMR_MOVES && ply != 0 && depth > 2 &&
                        flags == 0 && u.cap == EMPTY) {
                        i16 R = lmr_tab[depth < LMR_TD ? depth : LMR_TD - 1]
                                       [move_count < LMR_TM ? move_count : LMR_TM - 1];
                        /* A quiet reply that cut off this context before
                           gets one ply back if it still arrives late. */
                        if (node_type == NODE_PV || (R && (m == mg.cm || m == mg.fm)))
                            R = (R > 1) ? (i16)(R - 1) : 0;
                        new_depth = depth - 1 - R;
                        if (new_depth < 1) new_depth = 1;
                    }
                    if (new_depth < depth - 1) {
                        score = -alphabeta(p, new_depth, -alpha - 1, -alpha, ply + 1, child_half, NODE_CUT);
                        if (score > alpha)
                            score = -alphabeta(p, depth - 1, -alpha - 1, -alpha, ply + 1, child_half, child_type);
                        else
                            history_depth = new_depth + 1;
                    } else
                        score = -alphabeta(p, depth - 1, -alpha - 1, -alpha, ply + 1, child_half, child_type);
                    if (score > alpha && score < beta) {
                        score = -alphabeta(p, depth - 1, -beta, -alpha, ply + 1, child_half, NODE_PV);
                    }
                }
                if (!ply) root_score[root_index - 1] = score;
                if (score > best) {
                    best = score;
                    bestmove = m;
                    if (!ply) root_best_effort = nodes_search - root_move_start;
                    { /* extend this node's PV with the child's */
                        i16 pl = pv_len[ply + 1], k;
                        if (pl >= MAXPLY) pl = MAXPLY - 1;
                        pv[ply][0] = m;
                        for (k = 0; k < pl; k++) pv[ply][k + 1] = pv[ply + 1][k];
                        pv_len[ply] = pl + 1;
                    }
                }
                if (best > alpha) alpha = best;
                undo_move(p, m, &u);
                if (alpha >= beta) {
                    /* killer + history: a true quiet (no promo/ep/castle flag, empty
                       target) that caused the cutoff gets a depth^2 bonus; the deeper
                       the cutoff, the more reliable the move, so it dominates. */
                    if (ply && !stop_now && flags == 0 && u.cap == EMPTY) {
                        /* A prior TT cutoff already orders this move when the
                           position recurs. Keep two other refutations for this ply. */
                        if (m != killers[ply][0] &&
                            !(m == ttm && !in_check && node_type != NODE_PV &&
                              killers[ply][0] && killers[ply][1] && m != killers[ply][1] &&
                              tt.depth >= depth - 1 &&
                              (tt.flag == TT_LOWER || tt.flag == TT_EXACT) &&
                              tt.score >= beta)) {
                            killers[ply][1] = killers[ply][0];
                            killers[ply][0] = m;
                        }
                        qhist_update(us, pc, m, depth, mg.previous_to);
                        /* Null moves have no reply-ordering slot. */
                        if (path_move[ply - 1])
                            counter_move[(path_move[ply - 1] >> 6) & 0x3F]
                                        [CMI(path_pc[ply - 1])] = m;
                        if (ply >= 2 && path_move[ply - 2])
                            follow_move[(path_move[ply - 2] >> 6) & 0x3F]
                                       [CMI(path_pc[ply - 2])] = m;
                    }
                    break;                            /* beta cutoff */
                } else if (ply && node_type != NODE_ALL && score <= alpha0) {
                    /* A failed quiet at an expected all node tells us little
                       about its ordering in a position with a possible cutoff. */
                    if (!stop_now && flags == 0 && u.cap == EMPTY)
                        qhist_update(us, pc, m, -history_depth,
                                     mg.previous_to);
                }
            } else {
                undo_move(p, m, &u);
            }
        }
    }

    if (ply && rep_n > 0) rep_n--;           /* root has no search-path entry */
    if (!legal) {
        /* mate scores: -(MATE - ply) so the root prefers the SHORTEST mate.
           in_check was computed on entry at every ply, including the root. */
        Score r = in_check ? (Score)-(MATE - ply) : 0;
        if (ply && !stop_now)
            tt_store_slot(p, tt.slot, 0, depth, r, TT_EXACT, ply, tt.eval, tt.eval_valid);
        return r;
    }
    if (ply && !stop_now && (!upcoming || best > 0)) {
        /* Classify against the entry window; alpha has risen during search. */
        i16 flag = (best >= beta) ? TT_LOWER :
                   (best <= original_alpha) ? TT_UPPER : TT_EXACT;
        /* Learn an overestimate only when the search bound proves its direction. */
        if (depth >= 2 && depth <= 4 && rep_game && !in_check && !upcoming &&
            rep_prev_path[rep_n] == -1 && tt.eval_valid && bestmove &&
            !mfl(bestmove) && p->board[mto(bestmove)] == EMPTY &&
            tt.eval >= -4096 && tt.eval <= 4096 && best >= -4096 && best <= 4096) {
            i16 difference = tt.eval - best, sample = -1;
            if (flag != TT_LOWER && difference >= 64) {
                sample = difference / 4;
                if (sample > RFP_PAWN_CORRECTION_MAX) sample = RFP_PAWN_CORRECTION_MAX;
            } else if (flag != TT_UPPER && difference <= 16) sample = 0;
            if (sample >= 0) {
                u8 *entry = &rfp_pawn_correction[p->side][pawn_structure_byte(p)];
                *entry = (u8)((3 * *entry + sample) >> 2);
            }
        }
        tt_store_slot(p, tt.slot, bestmove, depth, best, flag, ply, tt.eval, tt.eval_valid);
    }
    return best;
}

void search_root(Pos *p, i16 maxdepth) {
    i16 d, i;
    Score prev = -INF;
    rep_prepare_game();
    root_n = gen_moves(p, root_m);
    for (i = 0; i < root_n; i++) root_score[i] = 0;
    if (nnue_ensure_default()) { nnue_reset(p); nnue_active = 1; }
    for (d = 1; d <= maxdepth; d++) {
        Score asp_lo = -INF, asp_hi = INF, bestscore = -INF, bsc = -INF;
        u16 bm = 0;
        i16 delta = ASP_DELTA;
        i16 bf = 0, bt = 0;
        clock_t t0, t1;
        u32 centis;

        if (prev > -(MATE - MAXPLY) && prev < MATE - MAXPLY) {
            asp_lo = prev - delta;
            asp_hi = prev + delta;
        }
        nodes_search = 0;
        t0 = engine_clock();
        rep_reset();
        for (;;) {
            bsc = alphabeta(p, d, asp_lo, asp_hi, 0, g_half, NODE_PV);
            bm = pv_len[0] ? pv[0][0] : 0;
            if (!pv_len[0]) break;
            if (bsc > asp_lo && bsc < asp_hi) break;
            if (bsc <= asp_lo) {
                asp_lo -= delta;
                if (asp_lo < -INF) asp_lo = -INF;
            } else {
                asp_hi += delta;
                if (asp_hi > INF) asp_hi = INF;
            }
            if (delta > 4096) { asp_lo = -INF; asp_hi = INF; }
            else delta *= 2;
        }
        prev = bestscore = bsc;
        bf = mfrom(bm); bt = mto(bm);
        t1 = engine_clock();
        centis = timing_centiseconds(t1 - t0);
        printf("depth %2d  score %5d  move %02X%02X  %8ld nodes  %4lu.%02lus\n",
               d, bestscore, bf, bt, (long)nodes_search,
               (unsigned long)(centis / 100), (unsigned long)(centis % 100));
    }
    nnue_active = 0;
}

/* CECP §10 thinking-output score: normal centipawns, but mate scores are
   reported as 100000+N ("mate in N moves") / -100000-N ("mated in N moves").
   The engine's internal mate score is MATE-ply (ply = distance from root to
   the terminal position), so N = (ply+1)/2. */
static i32 score_to_cecp(Score score) {
    if (score >= MATE - MAXPLY) {
        i16 n = (MATE - score + 1) / 2;
        return 100000L + (n < 1 ? 1 : n);
    }
    if (score <= -(MATE - MAXPLY)) {
        i16 n = (MATE + score + 1) / 2;
        return -(100000L + (n < 1 ? 1 : n));
    }
    return score;
}

/* print one move in coordinate notation (e2e4 / e7e8q) */
static void print_move(u16 m) {
    static const char pn[] = " PNBRQK";
    i16 f = mfrom(m), t = mto(m);
    printf("%c%c%c%c", 'a' + (f & 7), '1' + (f >> 4), 'a' + (t & 7), '1' + (t >> 4));
    if (ispromo(m)) printf("%c", pn[mfl(m) + 1]);
    printf(" ");
}

/* UCI spells promotion lower case and does not want the trailing space. */
static void print_move_uci(u16 m) {
    static const char pn[] = " pnbrqk";
    i16 f = mfrom(m), t = mto(m);
    printf("%c%c%c%c", 'a' + (f & 7), '1' + (f >> 4), 'a' + (t & 7), '1' + (t >> 4));
    if (ispromo(m)) printf("%c", pn[mfl(m) + 1]);
}

/* UCI score: centipawns relative to the side to move (the root score already
   is), with mate as `mate N` moves - not CECP's 100000+distance form. */
static void print_score_uci(Score score) {
    if (score >= MATE - MAXPLY) {
        i16 n = (MATE - score + 1) / 2;
        printf("score mate %d", n < 1 ? 1 : (int)n);
    } else if (score <= -(MATE - MAXPLY)) {
        i16 n = (MATE + score + 1) / 2;
        printf("score mate %d", -(n < 1 ? 1 : (int)n));
    } else {
        printf("score cp %d", (int)score);
    }
}

/* iterative deepening root search; returns best move (0 if aborted before any depth) */
u16 think_banked(Pos *p, i16 maxdepth, i16 banked) {
    i16 d, i;
    i16 extra_depth_available = 1;
#ifdef DBG_LOG
    i16 completed_depth = 0;        /* read only by the protocol log */
#endif
    u16 bestm = 0, prior_bestm = 0;
    Score prev = -INF;
    i32 cum = 0;                    /* nodes from finished depths; `go nodes`
                                       budgets a move, not a depth */
    clock_t t0 = vtime_mode ? 0 : engine_clock();
#ifdef TIME_TEST
    time_test_depth = 0;
#endif
    dbgf("think begin maxdepth=%d deadline=%ld\n", maxdepth, (long)deadline);
    rep_prepare_game();
    tt_new_search();
    /* Retain quiet ordering across turns while gradually expiring the
       bonuses and penalties learned in earlier positions. */
    {
        i16 side, kind, square;
        for (side = 0; side < 2; side++)
            for (kind = 0; kind < 6; kind++)
                for (square = 0; square < 64; square++)
                    qhist[side][kind][square] /= 2;
    }
    root_n = gen_moves(p, root_m);
    for (i = 0; i < root_n; i++) root_score[i] = 0;
    if (nnue_ensure_default()) { nnue_reset(p); nnue_active = 1; }
    for (d = 1; d <= maxdepth; d++) {
        Score asp_lo = -INF, asp_hi = INF, bsc = -INF;
        u16 bm = 0;
        u16 previous_move = bestm;
        u16 fail_high_move = 0;
        i16 delta = ASP_DELTA;
        if (vtime_mode) {
            if (vclock_budget_hit()) break;
        } else if (deadline > 0 && search_clock() >= deadline) break;
        if (node_limit && cum >= node_limit) break;     /* `go nodes`: spent */
        if (prev > -(MATE - MAXPLY) && prev < MATE - MAXPLY) {
            asp_lo = prev - delta;
            asp_hi = prev + delta;
        }
        nodes_search = 0;
        node_cap = node_limit ? node_limit - cum : 0;
        stop_now = 0;
        rep_reset();
        for (;;) {
            bsc = alphabeta(p, d, asp_lo, asp_hi, 0, g_half, NODE_PV);
            bm = pv_len[0] ? pv[0][0] : 0;
            if (stop_now) break;
            if (!pv_len[0]) break;
            if (bsc > asp_lo && bsc < asp_hi) break;
            if (bsc <= asp_lo) {
                fail_high_move = 0;
                asp_lo -= delta;
                if (asp_lo < -INF) asp_lo = -INF;
            } else {
                /* A new fail-high beats the previous move if that move was
                   searched first in this pass. Keep the proven challenger
                   through another completed fail-high of the same move. */
                /* A late first pass that confirms the same move for a
                   third depth can leave the remaining time in the bank. */
                if (banked && d >= 6 && delta == ASP_DELTA && bm == bestm &&
                    bestm == prior_bestm && root_m[0] == bestm &&
                    bsc < MATE - MAXPLY &&
                    (vtime_mode ? vclock_soft_retry_stop() :
                     (soft_deadline > 0 && soft_deadline < deadline && search_clock() >= soft_deadline))) {
                    dbgf("clock: stable fail-high at depth %d\n", d);
                    goto finish_search;
                }
                if (bm != fail_high_move)
                    fail_high_move = bestm && root_m[0] == bestm && bm != bestm ? bm : 0;
                asp_hi += delta;
                if (asp_hi > INF) asp_hi = INF;
            }
            if (delta > 4096) { asp_lo = -INF; asp_hi = INF; }
            else delta *= 2;
        }
        if (stop_now) {
            if (fail_high_move && !node_limit && (vtime_mode || deadline > 0))
                bestm = fail_high_move;
            break;
        }
        prev = bsc;
        prior_bestm = bestm;
        bestm = bm;
        cum += nodes_search;
#ifdef DBG_LOG
        completed_depth = d;
#endif
#ifdef TIME_TEST
        time_test_depth = d;
#endif
        if (uci_mode) {
            /* UCI `info`: milliseconds and nodes for the whole move, score from
               the side to move's point of view (which is what bsc already is).
               Adjudication by score and `-pgnout nodes=true` both read this. */
            i32 ms = vtime_mode ? vclock_elapsed_ms()
                                : (i32)((engine_clock() - t0) * 1000 / CLOCKS_PER_SEC);
            i32 reported_nodes = vtime_mode ? vtotal_nodes : cum;
            i32 nps = (ms > 0) ? (i32)((i64)reported_nodes * 1000 / ms) : 0;
            printf("info depth %d ", (int)d);
            print_score_uci(bsc);
            printf(" nodes %ld nps %ld time %ld", (long)reported_nodes,
                   (long)nps, (long)ms);
            if (pv_len[0]) {
                printf(" pv");
                for (i = 0; i < pv_len[0]; i++) {
                    printf(" ");
                    print_move_uci(pv[0][i]);
                }
            }
            printf("\n");
            fflush(stdout);
        } else if (post_on) {
            /* CECP §10 thinking output: ply score time(cs) nodes [*seldepth *speed *tbhits] pv.
               The optional ints are parsed seldepth speed tbhits (last = tbhits), so emit a
               0 tbhits to keep speed from being misread. */
            /* Virtual elapsed time includes earlier depths and aspiration
               retries, so report their cumulative nodes and modeled NPS too. */
            i32 cs = vtime_mode ? vclock_elapsed_ms() / 10
                               : (i32)((engine_clock() - t0) / (CLOCKS_PER_SEC / 100));
            i32 reported_nodes = vtime_mode ? vtotal_nodes : nodes_search;
            i32 nps = (cs > 0) ? (reported_nodes / cs * 100 + (reported_nodes % cs) * 100 / cs) : 0;
            printf("%d %ld %ld %ld %d %ld 0\t", d, (long)score_to_cecp(bsc), (long)cs,
                   (long)reported_nodes, d, (long)nps);
            for (i = 0; i < pv_len[0]; i++) print_move(pv[0][i]);
            printf("\n");
            fflush(stdout);
        }
        /* At the soft deadline, a new best move can earn one more depth.
           With a time bank, a stable best move can use the same allowance
           if most of the final aspiration pass went to alternatives. */
        if (vtime_mode ? vclock_soft_hit() :
            (soft_deadline > 0 && search_clock() >= soft_deadline)) {
            if (!extra_depth_available || !previous_move || !bm)
                break;
            if (bm == previous_move &&
                !(banked && d >= 5 && root_best_effort > 0 &&
                  root_best_effort <= (nodes_search - root_attempt_start) / 3))
                break;
            extra_depth_available = 0;
        }
    }
finish_search:
    dbgf("think end bestm=%04X stop=%d d=%d\n", (unsigned)bestm, (int)stop_now, completed_depth);
    /* Zero means no depth completed: xb_go already has a legal fallback.
       Do not return a merely pseudo-legal root move after an early timeout. */
    {
        i16 k2, have = 0;
        for (k2 = 0; k2 < root_n; k2++)
            if (root_m[k2] == bestm) { have = 1; break; }
        if (!have) {
            if (bestm) dbgf("think bestm=%04X NOT a root move\n", (unsigned)bestm);
            bestm = 0;
        }
    }
    nnue_active = 0;
    return bestm;
}

u16 think(Pos *p, i16 maxdepth) {
    return think_banked(p, maxdepth, 0);
}

/* ------------------------------------------------------------------ */
/* OpenBench bench                                                     */
/* ------------------------------------------------------------------ */
/* OpenBench invokes the engine as "<binary> bench", then scans stdout
   (from the bottom) for a "nodes" count and an "nps" value. The bench
   MUST be deterministic: fixed positions searched to a fixed depth, no
   time-based cutoffs (deadline stays 0). Run "chess bench [depth]"
   with an explicit depth to compare builds at the same workload. */

#define BENCH_DEPTH 8   /* shared native/DOS default; deep enough to catch a
                           ordering change that low depths hide (bench 6 misses
                           the counter-move/follow-up effect entirely). On the
                           8088 this is ~57 minutes of real work, so the VM
                           harnesses always pass an explicit depth. */

static const char *bench_fens[] = {
    "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1",
    "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1",
    "8/2p5/3p4/KP5r/1R3p1k/8/4P1P1/8 w - - 0 1",
    "r1bqkb1r/pppp1ppp/2n2n2/4p3/2B1P3/2N2N2/PPPP1PPP/R1BQK2R w KQkq - 0 1",
    "r1bq1rk1/pppp1ppp/2n2n2/2b1p3/2B1P3/2N2N2/PPPP1PPP/R1BQ1RK1 w - - 0 1",
    "4rrk1/ppp1bppp/2np1n2/8/2BP4/2N2N2/PP2BPPP/R4RK1 w - - 0 1",
    "r4rk1/1pp1qppp/p1np1n2/2b1p1B1/2B1P1b1/P1NP1N2/1PP1QPPP/R4RK1 w - - 0 10",
    "8/2p5/3p1k2/4p3/4P3/3P4/5PKP/8 b - - 0 1",
    /* Stockfish bench positions (standard chess) */
    "4rrk1/pp1n3p/3q2pQ/2p1pb2/2PP4/2P3N1/P2B2PP/4RRK1 b - - 7 19",
    "2rqkb1r/ppp2p2/2npb1p1/1N1Nn2p/2P1PP2/8/PP2B1PP/R1BQK2R b KQ - 0 11",
    "8/2p5/8/2kPKp1p/2p4P/2P5/3P4/8 w - - 0 1",
    "4k2r/1pb2ppp/1p2p3/1R1p4/3P4/2r1PN2/P4PPP/1R4K1 b - - 3 22",
};

#define BENCH_N ((int)(sizeof(bench_fens) / sizeof(bench_fens[0])))

#ifdef VCLOCK
i32 bench_nodes = 0;    /* node total of the last `bench`, for `calcheck` */
#endif

int bench(int depth) {
    i16 i, d, k;
    i32 total_nodes = 0;
#ifndef VCLOCK
    clock_t b0, b1;
#if defined(TIMING_DETAIL) && defined(__WATCOMC__)
    u32 bios0, bios1;
    u32 cnt0, cnt1;
#endif
#endif

    if (depth < 1) depth = BENCH_DEPTH;
    if (depth > 20) depth = 20;
    search_set_limits(0, 0);                     /* keep the search timing-independent */
    stop_now = 0;
    /* Reset the weighted counters so bench's reported NPS covers only this
       run. Without VCLOCK this clears vtotal_nodes and nothing else. */
    vclock_reset();

#ifndef VCLOCK
#if defined(TIMING_DETAIL) && defined(__WATCOMC__)
    bios0 = timing_bios_ticks();
    cnt0 = timing_counts();
#endif
    b0 = engine_clock();
#endif
    MAME_MARK(0x30);
    for (i = 0; i < BENCH_N; i++) {
        Pos p;
        i32 pos_nodes = 0;
        Score bestscore = -INF, prev = -INF;
        i16 bf = 0, bt = 0;
        clock_t t0, t1;
        u32 centis;

        MAME_MARK(0x50);
        parse_fen(&p, bench_fens[i]);
        g_sigs_n = 0;                            /* no game-history repetitions */
        search_clear_ordering();
        tt_clear();                              /* no cross-position TT reuse */
        root_n = gen_moves(&p, root_m);
        for (k = 0; k < root_n; k++) root_score[k] = 0;
        if (nnue_ensure_default()) { nnue_reset(&p); nnue_active = 1; }
        MAME_MARK(0x51);

        MAME_MARK(0x52);
        t0 = engine_clock();
        for (d = 1; d <= depth; d++) {
            Score asp_lo = -INF, asp_hi = INF, bsc = -INF;
            u16 bm = 0;
            i16 delta = ASP_DELTA;
            if (prev > -(MATE - MAXPLY) && prev < MATE - MAXPLY) {
                asp_lo = prev - delta;
                asp_hi = prev + delta;
            }
            nodes_search = 0;
            rep_reset();
            stop_now = 0;
            for (;;) {
                bsc = alphabeta(&p, d, asp_lo, asp_hi, 0, g_half, NODE_PV);
                bm = pv_len[0] ? pv[0][0] : 0;
                if (!pv_len[0]) break;
                if (bsc > asp_lo && bsc < asp_hi) break;
                if (bsc <= asp_lo) {
                    asp_lo -= delta;
                    if (asp_lo < -INF) asp_lo = -INF;
                } else {
                    asp_hi += delta;
                    if (asp_hi > INF) asp_hi = INF;
                }
                if (delta > 4096) { asp_lo = -INF; asp_hi = INF; }
                else delta *= 2;
            }
            prev = bsc;
            pos_nodes += nodes_search;
            if (d == depth) { bestscore = bsc; bf = mfrom(bm); bt = mto(bm); }
        }
        MAME_MARK(0x53);
        nnue_active = 0;
        t1 = engine_clock();
        centis = timing_centiseconds(t1 - t0);
        total_nodes += pos_nodes;
        printf("position %2d/%d  depth %2d  score %5d  move %02X%02X  n=%10ld  t=%4lu.%02lus\n",
               i + 1, BENCH_N, depth, bestscore, bf, bt, (long)pos_nodes,
               (unsigned long)(centis / 100), (unsigned long)(centis % 100));
    }
    MAME_MARK(0x31);
#ifndef VCLOCK
    b1 = engine_clock();
#if defined(TIMING_DETAIL) && defined(__WATCOMC__)
    bios1 = timing_bios_ticks();
    cnt1 = timing_counts();
#endif
#ifdef TIMING_DETAIL
    printf("bench raw_ms=%ld clock_hz=%ld\n",
           (long)(b1 - b0), (long)CLOCKS_PER_SEC);
#ifdef __WATCOMC__
    printf("bench bios_ticks=%lu bios_hz=18.20648193\n",
           (unsigned long)(bios1 - bios0));
    printf("bench pit_counts=%lu pit_hz=1193182\n",
           (unsigned long)(cnt1 - cnt0));
#endif
#endif
#endif

#ifdef PROFILE
    printf("repcost scan=%ld upscan=%ld lookup=%ld\n", (long)c_rep_scan,
           (long)c_rep_upscan, (long)c_rep_lookup);
#endif
    /* these two lines must stay the last output: OpenBench matches them
       scanning up from the bottom of stdout */
#ifdef VCLOCK
    printf("NPS is the weighted-model estimate x1000 for OpenBench's X.XX million display\n");
#endif
    printf("\nNodes searched : %ld\n", (long)total_nodes);
#ifdef VCLOCK
    bench_nodes = total_nodes;
    /* nps = what the weighted model predicts on the modeled CPU (default
       80286 @ 25 MHz); the host's real nps is irrelevant to the 16-bit target.
       x1000 so OpenBench displays it as X.XX million. */
    printf("NPS: %ld\n", (long)(vclock_est_nps(total_nodes) * 1000));
#else
    printf("NPS: %ld\n", b1 > b0 ? (long)timing_nps(total_nodes, b1 - b0) : (long)total_nodes);
#endif
    return 0;
}

#ifdef VCLOCK
/* `chess calcheck`: run the depth-4 bench and compare the model's cycles/node
   against the dated emulator references (vclock_calcheck). This is the gate
   `make test` runs so a row edit or a ratio-only refit cannot leave the table
   at the wrong absolute level. */
int calcheck(void) {
    int r = bench(4);
    if (r) return r;
    return (int)vclock_calcheck(bench_nodes);
}
#endif

#ifdef PROFILE
/* ------------------------------------------------------------------ */
/* profile: same 8-position suite as bench(), but resets the call/     */
/* feature counters first and reports a cost breakdown after. Depth    */
/* defaults to 4; identical search semantics to bench() so node counts */
/* stay the same (bench 4 with the TT; aspiration is applied too).     */
/* Builds need -DPROFILE.                                              */
/* ------------------------------------------------------------------ */
int profile(int depth) {
    i16 i, d, k;
    i32 total_nodes = 0;
    clock_t b0, b1;
    u32 centis;

    if (depth < 1) depth = BENCH_DEPTH;
    if (depth > 20) depth = 20;
    search_set_limits(0, 0);                     /* keep the search timing-independent */
    stop_now = 0;
    vclock_reset();   /* clear a stale virtual-time budget like bench() does */

    c_anodes = c_qnodes = c_nextmove = 0;
    c_nm_tt = c_nm_capscan = c_nm_qscan = c_nm_qret = c_nm_killer = c_nm_qsort = 0;
    c_make = c_undo = c_gen_moves = c_gen_caps = c_gen_quiets = 0;
    c_nn_make = c_nn_undo = c_nn_eval = c_refresh = c_flip = 0;
    c_isattacked = 0;
    c_possig = 0;
    c_tt_probe = 0;
    c_tt_store = 0;
    c_tt_eval = 0;
    c_q_eval_probe = 0;
    c_tt_hit = 0;
    c_tt_cut = 0;
    c_see = c_see_step = 0;
    c_lmp = c_lmp_probe = c_see_probe = 0;

    b0 = engine_clock();
    for (i = 0; i < BENCH_N; i++) {
        Pos p;
        i32 pos_nodes = 0;
        Score prev = -INF;
        i32 s_an = c_anodes, s_qn = c_qnodes, s_nm = c_nextmove;
        i32 s_mk = c_make, s_uc = c_undo, s_gm = c_gen_moves, s_gc = c_gen_caps, s_gq = c_gen_quiets;
        i32 s_nn = c_nn_make, s_nu = c_nn_undo, s_ev = c_nn_eval, s_rf = c_refresh;
        i32 s_at = c_isattacked, s_ps = c_possig;
        i32 s_tp = c_tt_probe, s_ts = c_tt_store;

        parse_fen(&p, bench_fens[i]);
        g_sigs_n = 0;                            /* no game-history repetitions */
        search_clear_ordering();
        tt_clear();                              /* no cross-position TT reuse */
        root_n = gen_moves(&p, root_m);
        for (k = 0; k < root_n; k++) root_score[k] = 0;
        if (nnue_ensure_default()) { nnue_reset(&p); nnue_active = 1; }

        for (d = 1; d <= depth; d++) {
            Score asp_lo = -INF, asp_hi = INF, bsc = -INF;
            i16 delta = ASP_DELTA;
            if (prev > -(MATE - MAXPLY) && prev < MATE - MAXPLY) {
                asp_lo = prev - delta;
                asp_hi = prev + delta;
            }
            nodes_search = 0;
            rep_reset();
            stop_now = 0;
            for (;;) {
                bsc = alphabeta(&p, d, asp_lo, asp_hi, 0, g_half, NODE_PV);
                if (!pv_len[0]) break;
                if (bsc > asp_lo && bsc < asp_hi) break;
                if (bsc <= asp_lo) {
                    asp_lo -= delta;
                    if (asp_lo < -INF) asp_lo = -INF;
                } else {
                    asp_hi += delta;
                    if (asp_hi > INF) asp_hi = INF;
                }
                if (delta > 4096) { asp_lo = -INF; asp_hi = INF; }
                else delta *= 2;
            }
            prev = bsc;
            pos_nodes += nodes_search;
        }
        nnue_active = 0;
        total_nodes += pos_nodes;
        printf("pos %d: nodes=%ld an=%ld qn=%ld nx=%ld mk=%ld uc=%ld gm=%ld gc=%ld gq=%ld "
               "nm=%ld nu=%ld ev=%ld rf=%ld at=%ld ps=%ld tp=%ld ts=%ld\n",
               i + 1, (long)pos_nodes, (long)(c_anodes - s_an), (long)(c_qnodes - s_qn),
               (long)(c_nextmove - s_nm), (long)(c_make - s_mk), (long)(c_undo - s_uc),
               (long)(c_gen_moves - s_gm), (long)(c_gen_caps - s_gc), (long)(c_gen_quiets - s_gq),
               (long)(c_nn_make - s_nn), (long)(c_nn_undo - s_nu), (long)(c_nn_eval - s_ev),
               (long)(c_refresh - s_rf), (long)(c_isattacked - s_at), (long)(c_possig - s_ps),
               (long)(c_tt_probe - s_tp), (long)(c_tt_store - s_ts));
    }
    b1 = engine_clock();
    centis = timing_centiseconds(b1 - b0);

    printf("profile depth=%d nodes=%ld time=%lu.%02lus nps=%ld\n",
           depth, (long)total_nodes,
           (unsigned long)(centis / 100), (unsigned long)(centis % 100),
           b1 > b0 ? (long)timing_nps(total_nodes, b1 - b0) : (long)total_nodes);
    printf("profile alphabeta=%ld qsearch=%ld next_move=%ld\n",
           (long)c_anodes, (long)c_qnodes, (long)c_nextmove);
    printf("profile make=%ld undo=%ld gen_moves=%ld gen_caps=%ld gen_quiets=%ld\n",
           (long)c_make, (long)c_undo, (long)c_gen_moves, (long)c_gen_caps, (long)c_gen_quiets);
    printf("profile nn_make=%ld nn_undo=%ld nn_eval=%ld refresh_rows=%ld flips=%ld\n",
           (long)c_nn_make, (long)c_nn_undo, (long)c_nn_eval, (long)c_refresh, (long)c_flip);
    printf("profile is_attacked=%ld pos_sig=%ld\n", (long)c_isattacked, (long)c_possig);
    printf("profile nm_tt=%ld nm_capscan=%ld nm_qscan=%ld nm_killer=%ld nm_qsort=%ld nm_qret=%ld\n",
           (long)c_nm_tt, (long)c_nm_capscan, (long)c_nm_qscan, (long)c_nm_killer,
           (long)c_nm_qsort, (long)c_nm_qret);
    printf("profile tt_probe=%ld tt_store=%ld tt_eval=%ld tt_hit=%ld tt_cut=%ld\n",
           (long)c_tt_probe, (long)c_tt_store, (long)c_tt_eval,
           (long)c_tt_hit, (long)c_tt_cut);
    printf("profile q_eval_probe=%ld\n", (long)c_q_eval_probe);
    printf("profile see=%ld see_step=%ld\n", (long)c_see, (long)c_see_step);
    printf("profile lmp=%ld probes=%ld see_probes=%ld\n",
           (long)c_lmp, (long)c_lmp_probe, (long)c_see_probe);
    printf("profile rep scans=%ld upscans=%ld lookups=%ld\n",
           (long)c_rep_scan, (long)c_rep_upscan, (long)c_rep_lookup);
    return 0;
}
#endif /* PROFILE */

#ifdef MAME_MARKERS
/* ------------------------------------------------------------------ */
/* `chess ttbench`: prices the alphabeta call-site TT logic that the    */
/* tp/ts rows do not cover - the probe's hit block (ttm copy, cutoff    */
/* eligibility, flag dispatch) and the store call-site gate plus flag   */
/* classification. Runs on bench position 1 against a controlled slot   */
/* (one stored EXACT entry, rep path primed as at a search node).       */
/* Markers 0x40-0x49 give exact Nimbus 80186 cycles; the ms output is a */
/* cross-check only (DOS clock() resolves at 55 ms).                    */
/* ------------------------------------------------------------------ */
int tt_bench(void) {
    static Pos pos;
    static TTData tt;
    static u16 list[256];
    i32 i, iters = 20000, sink = 0;
    i16 ply = 6, depth = 4;
    Score best = 100, beta = 100, alpha = 50, original_alpha = -50;
    clock_t t0, t1;
    i32 miss_ms, hit_ms, logic_ms, gate_ms, base_ms, pv_ms;

    parse_fen(&pos, bench_fens[0]);
    gen_moves(&pos, list);
    nnue_active = 0;
    stop_now = 0;
    rep_n = 1; rep_prev_path[0] = -1;   /* non-root node path, no cycle earlier */

    tt_clear();                          /* entry empty: every probe misses */
    t0 = engine_clock(); MAME_MARK(0x40);
    for (i = 0; i < iters; i++) if (tt_probe(&pos, ply, &tt)) sink++;
    MAME_MARK(0x41); t1 = engine_clock();
    miss_ms = (i32)(t1 - t0) * 1000 / CLOCKS_PER_SEC;

    tt_clear();                          /* stored entry: every probe hits */
    tt_store(&pos, list[0], 20, 100, TT_EXACT, ply, 100, 1);
    t0 = engine_clock(); MAME_MARK(0x42);
    for (i = 0; i < iters; i++) if (tt_probe(&pos, ply, &tt)) sink++;
    MAME_MARK(0x43); t1 = engine_clock();
    hit_ms = (i32)(t1 - t0) * 1000 / CLOCKS_PER_SEC;

    t0 = engine_clock(); MAME_MARK(0x44);
    for (i = 0; i < iters; i++) {
        u16 ttm = 0;
        if (tt_probe(&pos, ply, &tt)) {
            ttm = tt.move;
            if (NODE_CUT != NODE_PV && tt.depth >= depth && tt.score >= best &&
                rep_prev_path[rep_n - 1] == -1) {
                if (tt.flag == TT_EXACT) sink += ttm;
                else if (tt.flag == TT_LOWER && tt.score >= beta) sink++;
                else if (tt.flag == TT_UPPER && tt.score <= alpha) sink++;
            }
        }
    }
    MAME_MARK(0x45); t1 = engine_clock();
    logic_ms = (i32)(t1 - t0) * 1000 / CLOCKS_PER_SEC;

    t0 = engine_clock(); MAME_MARK(0x46);
    for (i = 0; i < iters; i++) {
        Score b = (Score)((i & 63) + 70);
        if (ply && !stop_now && (0 || b > 0)) {
            i16 flag = (b >= beta) ? TT_LOWER :
                       (b <= original_alpha) ? TT_UPPER : TT_EXACT;
            sink += flag;
        }
    }
    MAME_MARK(0x47); t1 = engine_clock();
    gate_ms = (i32)(t1 - t0) * 1000 / CLOCKS_PER_SEC;

    t0 = engine_clock(); MAME_MARK(0x4a);
    for (i = 0; i < iters; i++) {
        u16 ttm = 0;
        if (tt_probe(&pos, ply, &tt)) ttm = tt.move;
        sink += ttm;                    /* PV hit: copy only, no dispatch */
    }
    MAME_MARK(0x4b); t1 = engine_clock();
    pv_ms = (i32)(t1 - t0) * 1000 / CLOCKS_PER_SEC;

    t0 = engine_clock(); MAME_MARK(0x48);
    for (i = 0; i < iters; i++) {
        Score b = (Score)((i & 63) + 70);
        sink += b;
    }
    MAME_MARK(0x49); t1 = engine_clock();
    base_ms = (i32)(t1 - t0) * 1000 / CLOCKS_PER_SEC;

    printf("ttbench iters=%ld miss=%ld hit=%ld pv=%ld logic=%ld gate=%ld base=%ld sink=%ld\n",
           (long)iters, (long)miss_ms, (long)hit_ms, (long)pv_ms, (long)logic_ms,
           (long)gate_ms, (long)base_ms, (long)sink);
    return 0;
}
#endif /* MAME_MARKERS */

/* ------------------------------------------------------------------ */
/* search cost accounting (`chess sbench`): times the search's hot     */
/* primitives in isolation so the profile call counters can be charged. */
/* Averages over all 8 bench positions (they vary in density 5-48      */
/* moves). NNUE off. Prints ms/1000 calls; cycles/call = ms*clock_MHz.  */
/* ------------------------------------------------------------------ */
#ifdef MICROBENCH
int sbench(void) {
    static Pos pos;
    static u16 list[256];
    MGen mg;
    Undo u;
    u16 m;
    i16 i, iters, p;
    BenchTick t0, t1;
    i32 att = 0, caps = 0, quiets = 0, drain = 0, make10k = 0, sig = 0;
    i32 ttpr = 0, ttst = 0;
    TTData tt;

    nnue_active = 0;                                /* board-only make/undo */
    for (p = 0; p < BENCH_N; p++) {
        parse_fen(&pos, bench_fens[p]);
        gen_moves(&pos, list);

        iters = 1500;
        t0 = BENCH_NOW();
        MAME_MARK(0x10);
        for (i = 0; i < iters; i++) {
            BENCH_PROBE(is_attacked(&pos, pos.ks[0], 1));
            BENCH_PROBE(is_attacked(&pos, pos.ks[1], 0));
        }
        MAME_MARK(0x11);
        t1 = BENCH_NOW();
        att += BENCH_ACC(t0, t1);

        iters = 300;
        t0 = BENCH_NOW();
        MAME_MARK(0x12);
        for (i = 0; i < iters; i++) BENCH_PROBE(gen_caps(&pos, list));
        MAME_MARK(0x13);
        t1 = BENCH_NOW();
        caps += BENCH_ACC(t0, t1);

        t0 = BENCH_NOW();
        MAME_MARK(0x14);
        for (i = 0; i < iters; i++) BENCH_PROBE(gen_quiets(&pos, list));
        MAME_MARK(0x15);
        t1 = BENCH_NOW();
        quiets += BENCH_ACC(t0, t1);

        t0 = BENCH_NOW();
        MAME_MARK(0x16);
        for (i = 0; i < iters; i++) {
            mgen_init(&mg, 0, 0, 0, 0, 0, 0);
            while ((m = next_move(&pos, &mg)) != 0) BENCH_PROBE(m);
        }
        MAME_MARK(0x17);
        t1 = BENCH_NOW();
        drain += BENCH_ACC(t0, t1);

        iters = 2000;
        t0 = BENCH_NOW();
        MAME_MARK(0x18);
        for (i = 0; i < iters; i++) {
            do_make(&pos, list[0], &u);
            undo_move(&pos, list[0], &u);
        }
        MAME_MARK(0x19);
        t1 = BENCH_NOW();
        make10k += BENCH_ACC(t0, t1);

        iters = 400;
        t0 = BENCH_NOW();
        MAME_MARK(0x1a);
        for (i = 0; i < iters; i++) BENCH_PROBE(pos_sig(&pos));
        MAME_MARK(0x1b);
        t1 = BENCH_NOW();
        sig += BENCH_ACC(t0, t1);

        /* TT probe (hit path) + store, averaged over the 8 positions */
        iters = 2000;
        tt_clear();
        tt_store(&pos, list[0], 5, 100, TT_EXACT, 0, 100, 1);
        t0 = BENCH_NOW();
        MAME_MARK(0x1c);
        for (i = 0; i < iters; i++) BENCH_PROBE(tt_probe(&pos, 0, &tt));
        MAME_MARK(0x1d);
        t1 = BENCH_NOW();
        ttpr += BENCH_ACC(t0, t1);
        t0 = BENCH_NOW();
        MAME_MARK(0x1e);
        for (i = 0; i < iters; i++)
            tt_store_slot(&pos, tt.slot, list[0], 5, 100, TT_EXACT, 0, 100, 1);
        MAME_MARK(0x1f);
        t1 = BENCH_NOW();
        ttst += BENCH_ACC(t0, t1);
    }

    printf("sbench att=%ld caps=%ld quiets=%ld drain=%ld make10k=%ld sig=%ld "
           "ttprobe=%ld ttstore=%ld (%s)\n",
           BENCH_PER(att, 1500L * 2 * BENCH_N),
           BENCH_PER(caps, 300L * BENCH_N),
           BENCH_PER(quiets, 300L * BENCH_N),
           BENCH_PER(drain, 300L * BENCH_N),
           BENCH_PER(make10k, 2000L * BENCH_N),
           BENCH_PER(sig, 400L * BENCH_N),
           BENCH_PER(ttpr, 2000L * BENCH_N),
           BENCH_PER(ttst, 2000L * BENCH_N),
           BENCH_UNIT);
#ifdef TIMING_DETAIL
    printf("sbench raw_ms att=%ld caps=%ld quiets=%ld drain=%ld make=%ld sig=%ld "
           "ttprobe=%ld ttstore=%ld\n",
           (long)att, (long)caps, (long)quiets, (long)drain,
           (long)make10k, (long)sig, (long)ttpr, (long)ttst);
#endif
    return 0;
}
#endif /* MICROBENCH */


#ifdef REP_TEST
#include "tests/repetition_test.inc"
#endif

#ifdef SEE_TEST
#include "tests/see_test.inc"
#endif

#ifdef TIME_TEST
#include "tests/time_test.inc"
#endif
