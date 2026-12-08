/* tt.c - transposition table (Zobrist-keyed position cache)

   The 16-bit target uses separate far segments for the 64 KiB primary
   bank and the 16 KiB extra bank. GCC uses ordinary static arrays.

   A TT is a cache, not a content-addressed table: the index is a fold of the
   position signature's words, and a slot is used iff its stored key equals the
   probed position's key. Each position maps directly to one entry in one
   bank, so a miss does not need a second probe.

   Entry (16 bytes on both builds):
     key(8) | move(2) | score(2) | eval(2) | info(1) | stamp(1)
   info = depth (6 bits, 0..63) | flag (2 bits: EXACT/LOWER/UPPER/NONE).
   stamp = 7-bit search generation | low bit for static eval validity.
   NONE/depth 0 is an eval-only entry, never a search bound. The static eval
   is saved as soon as main search computes it, before pruning can return.

   The stored key is the full incremental position signature (Pos.sig), which
   includes side/castle/ep, so a key match means the same position - the stored
   move is therefore pseudo-legal without a separate validation pass.

   Replacement favors deeper entries and gives results from the current
   search priority over stale collisions of similar depth.

   Determinism: the probe/store logic is plain C, identical on gcc and the
   16-bit target, so node counts stay byte-identical across builds. The TT
   shrinks the tree, so the bench node counts and the vclock model must be
   re-verified (see vclock.c calibration notes). */

#include "engine.h"
#include <stddef.h>

#define TT_ENTRIES   4096          /* 65536 / 16 */
#define TT_MASK      (TT_ENTRIES - 1)
#define TT_EXTRA_ENTRIES 1024
#define TT_EXTRA_MASK (TT_EXTRA_ENTRIES - 1)
#define TT_EVAL_VALID 1
#define TT_GENERATION_MASK 0xFE
#define Q_EVAL_ENTRIES 256

/* Private static evals for recursive quiescence keep capture sequences
   from replacing entries used for full-depth search. */
#if defined(__WATCOMC__) && !defined(__386__)
static Sig __near q_eval_keys[Q_EVAL_ENTRIES];
static Score __near q_eval_scores[Q_EVAL_ENTRIES];
#else
static Sig q_eval_keys[Q_EVAL_ENTRIES];
static Score q_eval_scores[Q_EVAL_ENTRIES];
#endif

typedef struct {
    Sig key;               /* full position signature */
    u16 move;              /* best move (engine encoding) */
    Score score;           /* score with bound; mate values node-relative */
    Score eval;            /* raw side-to-move static eval, no mate conversion */
    u8 info;               /* depth (0..63) | flag << 6 */
    u8 stamp;               /* generation << 1 | eval valid */
} TTEnt;
typedef char tt_entry_size_must_be_16[(sizeof(TTEnt) == 16) ? 1 : -1];
static u8 tt_generation;

#if defined(__WATCOMC__) && !defined(__386__)
static TTEnt _far tt_table[TT_ENTRIES];   /* one 64 KB far segment */
static TTEnt _far tt_extra[TT_EXTRA_ENTRIES];
#else
static TTEnt tt_table[TT_ENTRIES];
static TTEnt tt_extra[TT_EXTRA_ENTRIES];
#endif

#if defined(PROFILE) || defined(VCLOCK)
i32 c_tt_probe = 0;                 /* tt_probe entries */
i32 c_tt_store = 0;                 /* tt_store entries */
i32 c_tt_eval = 0;                  /* tt_store_eval attempts */
i32 c_q_eval_probe = 0;             /* recursive quiescence cache probes */
i32 c_tt_hit = 0;                   /* probe hits seen by the search */
i32 c_tt_cut = 0;                   /* probe cutoffs taken */
#endif

#define TT_DEPTH(i)  ((i16)((i) & 0x3F))
#define TT_FLAG(i)   ((i16)((i) >> 6))
#define TT_INFO(d,f) ((u8)(((d) & 0x3F) | ((f) << 6)))

/* Fold the four words directly on DOS. The C path keeps the same word fold
   without relying on pointer aliasing. The table still checks the full key. */
#if defined(__WATCOMC__) && !defined(__386__)
static u16 tt_fold_key(const Sig *key);
#pragma aux tt_fold_key = \
    "mov ax, es:[bx]" \
    "xor ax, es:[bx+2]" \
    "xor ax, es:[bx+4]" \
    "xor ax, es:[bx+6]" \
    parm [es bx] value [ax] modify exact [ax]
#else
static u16 tt_fold_key(const Sig *key) {
    u16 w[4];
    memcpy(w, key, sizeof w);
    return (u16)(w[0] ^ w[1] ^ w[2] ^ w[3]);
}
#endif

/* The top three of sixteen high nibbles use the extra bank. Each primary
   slot receives thirteen folded keys and each extra slot receives twelve. */
static u16 tt_index(u16 key) {
    return key >= 0xD000U ? TT_ENTRIES + (key & TT_EXTRA_MASK) : key & TT_MASK;
}

#define TT_INDEX(p) tt_index(tt_fold_key(&(p)->sig))
#define TT_ENTRY(slot) ((slot) < TT_ENTRIES ? \
                       &tt_table[(slot)] : &tt_extra[(slot) - TT_ENTRIES])

/* Mate-score conversion between the search's ROOT-relative encoding and the
   entry's NODE-relative encoding. The search scores a position by the ply of
   the MATED LEAF: a node at ply P with mate distance d stores/returns
   +-(MATE - (P + d)) (the sign says who mates; P+d is the leaf's ply), and the
   root prefers the shortest mate via the larger magnitude. The entry stores
   the exact node-relative score +-(MATE - d): the distance d is a property of
   the POSITION, not the path, so it is ply-independent and no ply needs to be
   stored. Translating back at the probe's own ply +-(MATE - d - P2) =
   +-(MATE - (P2 + d)) yields the correct root-relative score for that position
   reached at any ply. */
/* Shift the ordinary score interval to start at zero. Word wrap puts
   negative mate scores above it, so one unsigned comparison finds both
   mate ranges. The adjustment itself is only needed for mate scores. */
#define TT_ORDINARY_MAX (MATE - MAXPLY - 1)
#define TT_MATE_SCORE(score) \
    ((u16)((u16)(score) + TT_ORDINARY_MAX) > 2U * TT_ORDINARY_MAX)

/* empty the table (bench positions, xboard new/setboard) */
void tt_clear(void) {
    i16 i;
    tt_generation = 0;
    for (i = 0; i < TT_ENTRIES; i++) {
        tt_table[i].key = 0;
        tt_table[i].info = 0;
        tt_table[i].move = 0;
        tt_table[i].score = 0;
        tt_table[i].eval = 0;
        tt_table[i].stamp = 0;
    }
    memset(tt_extra, 0, sizeof tt_extra);
    memset(q_eval_keys, 0, sizeof q_eval_keys);
}

Score tt_recursive_qeval(Pos *p) {
    u16 slot = (u16)p->sig & (Q_EVAL_ENTRIES - 1);
    Score score;
    PCOUNT(c_q_eval_probe);
    if (q_eval_keys[slot] == p->sig && p->sig != 0)
        return q_eval_scores[slot];
    score = evaluate(p);
    q_eval_keys[slot] = p->sig;
    q_eval_scores[slot] = score;
    return score;
}

void tt_new_search(void) {
    tt_generation = (u8)(tt_generation + 2);
}

#if defined(__WATCOMC__) && !defined(__386__)
/* Use one segment for the entry and one for the output record. The C
   hit path otherwise switches DS between most individual field accesses. */
typedef char tt_hit_offsets_must_match[
    offsetof(TTEnt, move) == 8 && offsetof(TTEnt, score) == 10 &&
    offsetof(TTEnt, eval) == 12 && offsetof(TTEnt, info) == 14 &&
    offsetof(TTEnt, stamp) == 15 && offsetof(TTData, move) == 0 &&
    offsetof(TTData, eval) == 4 && offsetof(TTData, flag) == 6 &&
    offsetof(TTData, depth) == 8 && offsetof(TTData, eval_valid) == 12 &&
    TT_EVAL_VALID == 1 ? 1 : -1];
static Score tt_load_hit(TTEnt *entry, TTData *data, u16 generation);
#pragma aux tt_load_hit = \
    "mov ax, [si+8]" \
    "mov es:[di], ax" \
    "mov ax, [si+12]" \
    "mov es:[di+4], ax" \
    "xor ah, ah" \
    "mov al, [si+14]" \
    "mov bx, ax" \
    "mov cl, 6" \
    "shr ax, cl" \
    "and bx, 3fh" \
    "mov es:[di+6], ax" \
    "mov es:[di+8], bx" \
    "mov al, [si+15]" \
    "and ax, 1" \
    "mov es:[di+12], ax" \
    "or al, dl" \
    "mov [si+15], al" \
    "mov ax, [si+10]" \
    parm [ds si] [es di] [dx] value [ax] modify exact [ax bx cx]
#endif

/* probe: 1 on a hit. Fills the stored move/score/flag/depth/eval. The stored
   node-relative mate score is translated back to root-relative at the caller's
   ply; bounds/ordering decisions are left to the caller. */
i16 tt_probe(Pos *p, i16 ply, TTData *data) {
    TTEnt *e;

    data->slot = (u16)TT_INDEX(p);
    data->eval = 0;
    data->eval_valid = 0;
    e = TT_ENTRY(data->slot);

    PCOUNT(c_tt_probe);

    if (e->info != 0 && e->key == p->sig) {
#if defined(__WATCOMC__) && !defined(__386__)
        Score score = tt_load_hit(e, data, tt_generation);
#else
        Score score = e->score;
        data->move = e->move;
        data->flag = TT_FLAG(e->info);
        data->depth = TT_DEPTH(e->info);
        data->eval = e->eval;
        data->eval_valid = e->stamp & TT_EVAL_VALID;
        e->stamp = (u8)(tt_generation | data->eval_valid);
#endif
        if (TT_MATE_SCORE(score)) score = (Score)(score < 0 ? score + ply : score - ply);
        data->score = score;
        return 1;
    }
    return 0;
}

/* Reuse the probed slot. A same-key write fills only eval, preserving every
   search-result field. On a collision, an eval-only write may replace an
   empty/eval-only entry but must not evict a searched entry. */
void tt_store_eval(Pos *p, u16 slot, Score eval) {
    TTEnt *e = TT_ENTRY(slot);
    PCOUNT(c_tt_eval);
    if (e->info != 0 && e->key != p->sig && TT_FLAG(e->info) != TT_NONE)
        return;
    if (e->info == 0 || e->key != p->sig) {
        e->key = p->sig;
        e->move = 0;
        e->score = 0;
        e->info = TT_INFO(0, TT_NONE);
    }
    e->eval = eval;
    e->stamp = tt_generation | TT_EVAL_VALID;
}

/* Preserve depth for the same position and for recent collisions. Age a
   prior-turn collision by two plies, up to four for older entries. */
void tt_store_slot(Pos *p, u16 slot, u16 move, i16 depth, Score score, i16 flag,
                   i16 ply, Score eval, i16 eval_valid) {
    TTEnt *e = TT_ENTRY(slot);

    PCOUNT(c_tt_store);

    if (depth < TT_DEPTH(e->info)) {
        u8 age = (u8)(tt_generation - (e->stamp & TT_GENERATION_MASK));
        if (!age || depth + (age == 2 ? 2 : 4) < TT_DEPTH(e->info) ||
            e->key == p->sig)
            return;
    }
    /* Game and benchmark root depth limits fit the 6-bit field. */
    if (TT_MATE_SCORE(score)) score = (Score)(score < 0 ? score - ply : score + ply);
    /* A node that did not need eval can retain a same-position cached value.
       Never carry an eval over from a different position sharing this slot. */
    if (!eval_valid && e->key == p->sig && (e->stamp & TT_EVAL_VALID)) {
        eval = e->eval;
        eval_valid = 1;
    }
    /* A fail-low supplies a bound, but no move that improved alpha.
       Keep an existing move for this position as the ordering hint. */
    if (flag != TT_UPPER || e->key != p->sig || !e->move)
        e->move = move;
    e->key = p->sig;
    e->score = score;
    e->eval = eval;
    e->info = TT_INFO(depth, flag);
    e->stamp = (u8)(tt_generation | eval_valid);
}

void tt_store(Pos *p, u16 move, i16 depth, Score score, i16 flag, i16 ply,
              Score eval, i16 eval_valid) {
    tt_store_slot(p, (u16)TT_INDEX(p), move, depth, score, flag, ply, eval, eval_valid);
}
