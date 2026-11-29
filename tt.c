/* tt.c - transposition table (Zobrist-keyed position cache)

   One 64 KB far table on the 16-bit target (4096 x 16-byte entries, a single
   far segment in the large model), a plain static array on the gcc build.

   The index is a fold of the position signature's words. Each bucket holds
   two adjacent slots, with the hashed slot checked first. Both slots use
   full key comparisons. The single far table keeps near data free for search.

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

#define TT_ENTRIES   4096          /* 65536 / 16 */
#define TT_MASK      (TT_ENTRIES - 1)
#define TT_EVAL_VALID 1
#define TT_GENERATION_MASK 0xFE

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
#else
static TTEnt tt_table[TT_ENTRIES];
#endif

#if defined(PROFILE) || defined(VCLOCK)
i32 c_tt_probe = 0;                 /* tt_probe entries */
i32 c_tt_store = 0;                 /* tt_store entries */
i32 c_tt_eval = 0;                  /* tt_store_eval attempts */
i32 c_tt_hit = 0;                   /* probe hits seen by the search */
i32 c_tt_cut = 0;                   /* probe cutoffs taken */
i32 c_tt_alt_probe = 0;             /* probes that reach the second slot */
i32 c_tt_alt_hit = 0;               /* hits in the second slot */
#endif

#define TT_DEPTH(i)  ((i16)((i) & 0x3F))
#define TT_FLAG(i)   ((i16)((i) >> 6))
#define TT_INFO(d,f) ((u8)(((d) & 0x3F) | ((f) << 6)))
#define TT_HAS_BOUND(i) ((i) != 0 && TT_FLAG(i) != TT_NONE)

/* Fold the four words directly on DOS. The C path keeps the same word fold
   without relying on pointer aliasing. Both slots still check the full key. */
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

#define TT_INDEX(p) (tt_fold_key(&(p)->sig) & TT_MASK)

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
static Score tt_score_to_node(Score s, i16 ply) {   /* root-rel -> node-rel */
    if (s >= MATE - MAXPLY) return (Score)(s + ply);
    if (s <= -MATE + MAXPLY) return (Score)(s - ply);
    return s;
}

static Score tt_score_from_node(Score s, i16 ply) { /* node-rel -> root-rel */
    if (s >= MATE - MAXPLY) return (Score)(s - ply);
    if (s <= -MATE + MAXPLY) return (Score)(s + ply);
    return s;
}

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
}

void tt_new_search(void) {
    tt_generation = (u8)(tt_generation + 2);
}

/* probe: 1 on a hit. Fills the stored move/score/flag/depth/eval. The stored
   node-relative mate score is translated back to root-relative at the caller's
   ply; bounds/ordering decisions are left to the caller. */
i16 tt_probe(Pos *p, i16 ply, TTData *data) {
    TTEnt *e;

    data->slot = (u16)TT_INDEX(p);
    data->eval = 0;
    data->eval_valid = 0;
    e = &tt_table[data->slot];

    PCOUNT(c_tt_probe);

    if (e->info == 0 || e->key != p->sig) {
        u16 alternate = data->slot ^ 1;
        TTEnt *other = &tt_table[alternate];
        PCOUNT(c_tt_alt_probe);
        if (other->info == 0 || other->key != p->sig) {
            if (TT_HAS_BOUND(e->info) && !TT_HAS_BOUND(other->info))
                data->slot = alternate;
            return 0;
        }
        e = other;
        data->slot = alternate;
        PCOUNT(c_tt_alt_hit);
    }
    data->move = e->move;
    data->score = tt_score_from_node(e->score, ply);
    data->flag = TT_FLAG(e->info);
    data->depth = TT_DEPTH(e->info);
    data->eval = e->eval;
    data->eval_valid = e->stamp & TT_EVAL_VALID;
    e->stamp = (u8)(tt_generation | data->eval_valid);
    return 1;
}

/* Reuse the probed slot. A same-key write fills only eval, preserving every
   search-result field. On a collision, an eval-only write may replace an
   empty/eval-only entry but must not evict a searched entry. */
void tt_store_eval(Pos *p, u16 slot, Score eval) {
    TTEnt *e = &tt_table[slot];
    PCOUNT(c_tt_eval);
    if (TT_HAS_BOUND(e->info) && e->key != p->sig)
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

/* Empty and eval-only slots rank below every searched result. Age a
   prior-turn collision by two plies, up to four for older entries. */
static i16 tt_replacement_depth(TTEnt *e) {
    u8 age, info = e->info;
    if (info == 0) return -6;
    if (TT_FLAG(info) == TT_NONE) return -5;
    age = (u8)(tt_generation - (e->stamp & TT_GENERATION_MASK));
    return TT_DEPTH(info) - (!age ? 0 : age == 2 ? 2 : 4);
}

void tt_store(Pos *p, u16 move, i16 depth, Score score, i16 flag, i16 ply,
              Score eval, i16 eval_valid) {
    i16 index = (i16)TT_INDEX(p);
    TTEnt *e = &tt_table[index];

    PCOUNT(c_tt_store);

    if (e->info != 0 && e->key == p->sig) {
        if (depth < TT_DEPTH(e->info)) return;
    } else {
        TTEnt *other = &tt_table[index ^ 1];
        if (other->info != 0 && other->key == p->sig) {
            if (depth < TT_DEPTH(other->info)) return;
            e = other;
        } else {
            i16 replace = tt_replacement_depth(e);
            i16 alternate = tt_replacement_depth(other);
            if (alternate < replace) {
                e = other;
                replace = alternate;
            }
            if (depth < replace) return;
        }
    }
    /* Game and benchmark root depth limits fit the 6-bit field. */
    score = tt_score_to_node(score, ply);
    /* A node that did not need eval can retain a same-position cached value.
       Never carry an eval over from a different position sharing this slot. */
    if (!eval_valid && e->key == p->sig && (e->stamp & TT_EVAL_VALID)) {
        eval = e->eval;
        eval_valid = 1;
    }
    e->key = p->sig;
    e->move = move;
    e->score = score;
    e->eval = eval;
    e->info = TT_INFO(depth, flag);
    e->stamp = (u8)(tt_generation | eval_valid);
}
