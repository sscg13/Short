/* SEARCH_TEST only: null-state round trips and killer move-set regressions.
   Static scratch keeps diagnostic buffers off the DOS search stack. */
static i16 st_checks, st_fails;
static Pos st_hash_pos;
static u16 st_all[256], st_got[256];

static void st_check(i16 ok, const char *label) {
    st_checks++;
    if (!ok) { st_fails++; printf("searchtest FAIL: %s\n", label); }
}

static i16 st_same(const Pos *a, const Pos *b) {
    return !memcmp(a->board, b->board, sizeof a->board) &&
           a->side == b->side && a->castle == b->castle && a->ep == b->ep &&
           a->ks[0] == b->ks[0] && a->ks[1] == b->ks[1] && a->sig == b->sig;
}

static void st_hash(Pos *p) {
    st_hash_pos = *p;
    zob_compute(&st_hash_pos);
    st_check(p->sig == st_hash_pos.sig, "incremental hash equals full hash");
}

static int search_state_selftest(void) {
    static const char *null_fens[] = {
        "rnbqkbnr/pppppppp/8/8/6P1/8/PPPPPP1P/RNBQKBNR b KQkq g3 0 1",
        "rnbqkbnr/pppppp1p/8/6p1/8/8/PPPPPPPP/RNBQKBNR w KQkq g6 0 2",
        "4k3/8/8/3pP3/8/8/8/4K3 w - d6 0 1",
        "4k3/8/8/8/3Pp3/8/8/4K3 b - d3 0 1",
        "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1",
        "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR b KQkq - 0 1"
    };
    static const char *killer_fens[] = {
        "rnbqkbnr/ppp1pppp/8/8/4p3/3B4/PPPP1PPP/RNBQK1NR w KQkq - 0 3",
        "rnbqk1nr/pppp1ppp/3b4/4P3/8/8/PPP1PPPP/RNBQKBNR b KQkq - 0 3"
    };
    static const char *promotion_fens[] = {
        "4k3/3P4/8/8/8/8/8/4K3 w - - 0 1",
        "4k3/8/8/8/8/8/3p4/4K3 b - - 0 1"
    };
    static Pos p, original, passed;
    MGen mg;
    Undo u;
    Score initial, parent_score;
    u16 candidate, m;
    i16 c, ep, nested_ep, n, i, j, k, slot, na, expected;
    st_checks = st_fails = 0;
    nnue_active = nnue_enabled;
    for (c = 0; c < 6; c++) {
        parse_fen(&p, null_fens[c]);
        original = p;
        nnue_reset(&p);
        initial = evaluate(&p);
        ep = nm_make(&p);
        st_check(ep == original.ep && p.ep == -1 && p.side == (original.side ^ 1),
                 "null expires EP and flips side");
        st_hash(&p);
        passed = p;
        parent_score = evaluate(&p);
        nested_ep = nm_make(&p);
        st_check(nested_ep == -1 && p.ep == -1 && p.side == original.side,
                 "nested null cannot revive EP");
        st_hash(&p);
        nm_undo(&p, nested_ep);
        st_check(st_same(&p, &passed), "nested null restores parent");
        n = gen_moves(&p, st_all);
        for (i = 0; i < n; i++) {
            st_check(mfl(st_all[i]) != MF_EP, "no EP move after null");
            do_make(&p, st_all[i], &u);
            st_hash(&p);
            (void)evaluate(&p);  /* materialize lazy child accumulators */
            undo_move(&p, st_all[i], &u);
            st_check(st_same(&p, &passed), "real child restores null parent");
            st_check(evaluate(&p) == parent_score, "NNUE child undo restores score");
        }
        nm_undo(&p, ep);
        st_check(st_same(&p, &original), "null undo restores complete position");
        st_hash(&p);
        st_check(evaluate(&p) == initial, "null undo restores NNUE score");
        n = gen_caps(&p, st_all);
        expected = 0;
        for (i = 0; i < n; i++) if (mfl(st_all[i]) == MF_EP) expected++;
        if (c == 2 || c == 3) st_check(expected == 1, "real EP right restored");
    }
    /* Both colours, friendly/enemy blockers, clear path, wrong start rank,
       occupied destination, and either killer slot. Compare whole move sets. */
    for (c = 0; c < 2; c++) {
        i16 from = c ? 0x63 : 0x13, fwd = c ? -16 : 16;
        i16 to = from + 2 * fwd;
        for (k = 0; k < 5; k++) {
            parse_fen(&p, killer_fens[c]);
            candidate = MK(to, from, 0, 0);
            if (k == 1) p.board[from + fwd] = c ? WB : BB;
            if (k >= 2) p.board[from + fwd] = EMPTY;
            if (k == 3) {
                p.board[from + fwd] = p.board[from]; p.board[from] = EMPTY;
                candidate = MK(to + fwd, from + fwd, 0, 0);
            }
            if (k == 4) p.board[to] = c ? WN : BN;
            expected = k == 2;
            st_check(quiet_killer_ok(&p, candidate) == expected,
                     "pawn killer requires start rank and empty path/destination");
            for (slot = 0; slot < 2; slot++) {
                n = gen_moves(&p, st_all); na = 0;
                mgen_init(&mg, 0, slot ? 0 : candidate, slot ? candidate : 0, 0, 0, 0);
                while ((m = next_move(&p, &mg)) != 0 && na < 256) st_got[na++] = m;
                st_check(na == n && m == 0, "killer picker move count equals generator");
                for (i = 0; i < n; i++) {
                    j = 0;
                    for (ep = 0; ep < na; ep++) if (st_got[ep] == st_all[i]) j++;
                    st_check(j == 1, "killer picker yields each generated move once");
                }
            }
        }
    }
    {
        u16 winning = MK(0x26, 0x17, 0, 0);   /* h2xg3 */
        u16 losing = MK(0x43, 0x33, 0, 0);    /* Qd4xd5, met by ...Rxd5 */
        u16 killer = MK(0x07, 0x06, 0, 0);    /* Kg1-h1 */
        parse_fen(&p, "k2r4/8/8/3p4/3Q4/6p1/7P/6K1 w - - 0 1");
        st_check(see_ge(&p, winning, 0) && !see_ge(&p, losing, 0),
                 "capture deferral test has both SEE outcomes");
        n = gen_moves(&p, st_all);
        mgen_init(&mg, 0, killer, 0, 0, 0, 0);
        mg.defer_losing = 1;
        na = 0;
        while ((m = next_move(&p, &mg)) != 0 && na < 256) st_got[na++] = m;
        st_check(na >= 3 && st_got[0] == winning && st_got[1] == killer &&
                 st_got[2] == losing, "picker defers only the losing capture behind the killer");
        st_check(na == n && m == 0, "capture deferral preserves move count");
        for (i = 0; i < n; i++) {
            j = 0;
            for (k = 0; k < na; k++) if (st_got[k] == st_all[i]) j++;
            st_check(j == 1, "capture deferral yields each generated move once");
        }
    }
    /* The last capture can be returned directly unless it was the TT move. */
    parse_fen(&p, "k7/8/8/3p4/4P3/8/8/7K w - - 0 1");
    candidate = MK(0x43, 0x34, 0, 0);
    mg.list = movebuf[0];
    mg.n = gen_caps(&p, mg.list);
    mg.idx = 0;
    m = next_qcapture(&p, &mg);
    st_check(m == candidate && !next_qcapture(&p, &mg), "qsearch yields the sole capture once");
    mgen_init(&mg, 0, 0, 0, candidate, 0, 0);
    st_check(next_move(&p, &mg) == candidate, "sole capture can be the TT move");
    n = 0;
    while ((m = next_move(&p, &mg)) != 0) {
        if (m == candidate) n++;
    }
    st_check(n == 0, "capture stage skips the already returned TT move");

    /* A former rook killer can match a pawn push only with a promotion. */
    for (c = 0; c < 2; c++) {
        i16 from = c ? 0x13 : 0x63, to = c ? 0x03 : 0x73;
        parse_fen(&p, promotion_fens[c]);
        candidate = MK(to, from, 0, 0);
        st_check(!quiet_killer_ok(&p, candidate), "pawn killer requires promotion on the last rank");
        mgen_init(&mg, 0, candidate, 0, 0, 0, 0);
        n = 0;
        while ((m = next_move(&p, &mg)) != 0) {
            if (mfrom(m) == from && mto(m) == to) {
                st_check(ispromo(m), "picker emits only promotions for the pawn push");
                n++;
            }
        }
        st_check(n == 4, "picker keeps all four promotions");
    }
    {
        TTData hit;
        u16 remembered = MK(0x30, 0x20, 0, 0);
        u16 replacement = MK(0x31, 0x21, 0, 0);
        /* The index mask discards these distinct high bits of the key. */
        p.sig = 0x1000;
        original.sig = 0x2000;
        tt_clear();
        tt_store(&p, 0, 8, 70, TT_EXACT, 0, 42, 1);
        tt_store(&original, 0, 6, 30, TT_LOWER, 0, 0, 0);
        st_check(tt_probe(&p, 0, &hit) && hit.depth == 8 && hit.eval_valid &&
                 hit.eval == 42, "TT preserves deeper recent collision");
        tt_new_search();
        st_check(!tt_probe(&original, 0, &hit), "TT collision misses");
        tt_store_eval(&original, hit.slot, 12);
        tt_store(&p, 0, 7, 30, TT_LOWER, 0, 0, 0);
        tt_store(&original, 0, 5, 30, TT_LOWER, 0, 0, 0);
        st_check(tt_probe(&p, 0, &hit) && hit.depth == 8 && hit.eval == 42,
                 "TT preserves searched result and refreshes its generation");
        tt_store(&original, 0, 6, 30, TT_LOWER, 0, 0, 0);
        st_check(!tt_probe(&original, 0, &hit), "TT protects a recently probed result");
        tt_new_search();
        tt_store(&original, 0, 6, 30, TT_LOWER, 0, 0, 0);
        st_check(tt_probe(&original, 0, &hit) && hit.depth == 6 && !hit.eval_valid,
                 "TT ages a stale collision and discards its static eval");
        {
            static const struct {
                i16 old_flag, new_flag, age, depth, same_key, replace;
                const char *name;
            } cases[] = {
                { TT_UPPER, TT_EXACT, 1, 5, 0, 1, "TT exact replaces an aged upper within three plies" },
                { TT_UPPER, TT_EXACT, 2, 3, 0, 1, "TT exact replaces an older upper within five plies" },
                { TT_UPPER, TT_EXACT, 1, 4, 0, 0, "TT ages an upper by only one additional ply" },
                { TT_UPPER, TT_LOWER, 1, 5, 0, 0, "TT cutoff uses the ordinary gap for an aged upper" },
                { TT_UPPER, TT_LOWER, 2, 3, 0, 0, "TT cutoff uses the ordinary gap for an older upper" },
                { TT_UPPER, TT_UPPER, 1, 5, 0, 0, "TT upper keeps the ordinary collision allowance" },
                { TT_LOWER, TT_EXACT, 1, 5, 0, 0, "TT protects an aged lower at the extra boundary" },
                { TT_EXACT, TT_LOWER, 1, 5, 0, 0, "TT protects an aged exact result at the extra boundary" },
                { TT_UPPER, TT_EXACT, 0, 5, 0, 0, "TT protects a current-generation upper" },
                { TT_UPPER, TT_EXACT, 1, 5, 1, 0, "TT depth protection applies to the same position" }
            };
            i16 j;
            for (j = 0; j < (i16)(sizeof cases / sizeof cases[0]); ++j) {
                i16 age;
                tt_clear();
                tt_store(&p, remembered, 8, 70, cases[j].old_flag, 0, 42, 1);
                for (age = 0; age < cases[j].age; ++age) tt_new_search();
                tt_store(cases[j].same_key ? &p : &original, replacement,
                         cases[j].depth, 20, cases[j].new_flag, 0, 0, 0);
                if (cases[j].replace)
                    st_check(tt_probe(&original, 0, &hit) && hit.depth == cases[j].depth &&
                             hit.flag == cases[j].new_flag && hit.move == replacement &&
                             hit.score == 20 && !hit.eval_valid, cases[j].name);
                else
                    st_check(tt_probe(&p, 0, &hit) && hit.depth == 8 &&
                             hit.flag == cases[j].old_flag && hit.move == remembered &&
                             hit.score == 70 && hit.eval_valid && hit.eval == 42, cases[j].name);
            }
        }

        tt_clear();
        tt_store(&p, remembered, 7, 40, TT_LOWER, 0, 0, 0);
        tt_store(&p, replacement, 8, 20, TT_UPPER, 0, 0, 0);
        st_check(tt_probe(&p, 0, &hit) && hit.move == remembered &&
                 hit.depth == 8 && hit.score == 20 && hit.flag == TT_UPPER,
                 "TT fail-low preserves the same-key move and updates the bound");
        tt_store(&original, replacement, 9, 10, TT_UPPER, 0, 0, 0);
        st_check(tt_probe(&original, 0, &hit) && hit.move == replacement,
                 "TT fail-low on a colliding key stores its own move");
        tt_store(&original, remembered, 9, 30, TT_LOWER, 0, 0, 0);
        st_check(tt_probe(&original, 0, &hit) && hit.move == remembered,
                 "TT lower bound replaces the same-key move");
        tt_clear();
        p.sig = 0xC000;
        original.sig = 0xD000;
        tt_store(&p, remembered, 7, 40, TT_LOWER, 0, 0, 0);
        st_check(!tt_probe(&original, 0, &hit), "TT extra bank starts empty");
        tt_store_eval(&original, hit.slot, 12);
        st_check(tt_probe(&original, 0, &hit) && hit.eval_valid && hit.eval == 12,
                 "TT extra bank preserves static eval in the probed slot");
        st_check(tt_probe(&p, 0, &hit) && hit.move == remembered && hit.depth == 7,
                 "TT extra bank keeps the matching primary-bank index independent");
        original.sig = 0xD3FF;
        tt_store(&original, replacement, 9, 10, TT_EXACT, 0, 0, 0);
        st_check(tt_probe(&original, 0, &hit) && hit.move == replacement && hit.depth == 9,
                 "TT stores the final extra-bank entry");
        tt_clear();
        st_check(!tt_probe(&p, 0, &hit) && !tt_probe(&original, 0, &hit),
                 "TT clear empties both banks");
    }
    nnue_active = 0;
    printf("searchtest: checks=%d failures=%d\n", st_checks, st_fails);
    return st_fails != 0;
}
