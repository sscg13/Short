/* Diagnostic-only SEE oracle and integration checks. No shipping footprint. */
typedef struct { const char *fen; i16 from, to, flags, expected; } SeeCase;
static const SeeCase see_cases[] = {
    { "7k/8/8/4p3/3Q4/8/8/K7 w - - 0 1", 0x33,0x44,0,1 },
    { "7k/8/5p2/4p3/3Q4/8/8/K7 w - - 0 1", 0x33,0x44,0,0 },
    { "7k/8/5p2/4p3/3P4/8/8/K7 w - - 0 1", 0x33,0x44,0,1 },
    { "7k/8/5n2/4p3/3Q4/8/8/K7 w - - 0 1", 0x33,0x44,0,1 },
    { "7k/8/6n1/4p3/3Q4/8/8/K7 w - - 0 1", 0x33,0x44,0,0 },
    { "7k/8/8/4p2r/3Q4/8/8/K7 w - - 0 1", 0x33,0x44,0,0 },
    { "7k/8/8/1r2p3/3Q4/8/8/K7 w - - 0 1", 0x33,0x44,0,0 },
    { "7k/8/4r3/4p3/3Q4/8/8/K7 w - - 0 1", 0x33,0x44,0,0 },
    { "7k/8/5b2/4p3/3Q4/8/8/K7 w - - 0 1", 0x33,0x44,0,0 },
    { "7k/8/2b5/3p4/2Q5/8/8/K7 w - - 0 1", 0x32,0x43,0,0 },
    { "7k/8/4q3/4r3/3Q4/8/8/K3R3 w - - 0 1", 0x33,0x44,0,1 },
    { "7k/8/4q3/4r3/3Q4/8/8/K7 w - - 0 1", 0x33,0x44,0,0 },
    { "7k/8/4q3/4r3/3Q1P2/8/8/K7 w - - 0 1", 0x33,0x44,0,1 },
    { "4k3/8/4n3/2p5/1Q6/8/8/K3R3 w - - 0 1", 0x31,0x42,0,1 },
    { "4k3/8/4r3/3p4/2Q5/8/8/K3R3 w - - 0 1", 0x32,0x43,0,1 },
    { "8/8/5k2/4p3/3Q4/8/8/K7 w - - 0 1", 0x33,0x44,0,0 },
    { "8/8/5k2/4p3/3Q1P2/8/8/K7 w - - 0 1", 0x33,0x44,0,1 },
    { "7k/8/8/3pP3/8/8/8/K7 w - d6 0 1", 0x44,0x53,MF_EP,1 },
    { "k6r/6P1/8/8/8/8/8/K7 w - - 0 1", 0x66,0x77,MF_PROMO_Q,1 },
    { "k7/8/8/8/8/4p3/3K4/8 w - - 0 1", 0x13,0x24,0,1 },
    { "7k/8/8/8/8/8/1pQ5/2r4K w - - 0 1", 0x12,0x02,0,1 }
};

typedef struct { const char *fen; i16 from, to, threshold, expected; } SeeThresholdCase;
static const SeeThresholdCase see_threshold_cases[] = {
    { "7k/8/5p2/4p3/3Q4/8/8/K7 w - - 0 1", 0x33,0x44,-800,1 },
    { "7k/8/5p2/4p3/3Q4/8/8/K7 w - - 0 1", 0x33,0x44,-799,0 },
    { "7k/8/8/5p2/3Q4/8/8/K7 w - - 0 1", 0x33,0x34,-900,1 },
    { "7k/8/8/5p2/3Q4/8/8/K7 w - - 0 1", 0x33,0x34,-899,0 },
    { "7k/8/8/5p2/3Q4/5P2/8/K7 w - - 0 1", 0x33,0x34,-800,1 },
    { "7k/8/8/5p2/3Q4/5P2/8/K7 w - - 0 1", 0x33,0x34,-799,0 },
    { "7k/6p1/8/8/4N3/8/8/K7 w - - 0 1", 0x34,0x55,-320,1 },
    { "7k/6p1/8/8/4N3/8/8/K7 w - - 0 1", 0x34,0x55,-319,0 },
    { "7k/8/5p2/4p3/8/3N4/8/K7 w - - 0 1", 0x23,0x44,-180,0 },
    { "7k/8/5p2/4p3/8/3N4/8/K7 w - - 0 1", 0x23,0x44,-320,1 }
};

static i16 see_test_value(i16 pc) {
    static const i16 values[7] = {0,100,320,330,500,900,10000};
    return values[TY(pc)];
}

/* Independent full swap list: use real movegen/make/unmake and propagate
   material scores backwards. Skip exchanges with tied least attackers (their
   x-rays can depend on which equal-value piece is chosen) or promotions. */
static i16 see_oracle(Pos *p, u16 initial, i16 *score) {
    static Undo undo[32];
    static u16 moves[32], list[256];
    i16 gain[32], depth = 0, to = mto(initial), target, skip = 0, d;
    if (mfl(initial) || TY(p->board[mfrom(initial)]) == 6) return 0;
    gain[0] = see_test_value(p->board[to]);
    target = see_test_value(p->board[mfrom(initial)]);
    moves[0] = initial;
    do_make(p, initial, &undo[0]);
    for (;;) {
        i16 i, n = gen_caps(p, list), least = 11000, ties = 0;
        u16 selected = 0;
        for (i = 0; i < n; ++i) {
            Undo u;
            u16 m = list[i];
            i16 val, legal;
            if (mto(m) != to) continue;
            val = see_test_value(p->board[mfrom(m)]);
            do_make(p, m, &u);
            legal = !is_attacked(p, p->ks[p->side ^ 1], p->side);
            undo_move(p, m, &u);
            if (!legal) continue;
            if (ispromo(m)) { skip = 1; break; }
            if (val < least) { least = val; selected = m; ties = 1; }
            else if (val == least) ++ties;
        }
        if (skip || ties > 1) { skip = 1; break; }
        if (!selected) break;
        if (depth == 31) { skip = 1; break; }
        ++depth;
        gain[depth] = target - gain[depth - 1];
        target = least;
        moves[depth] = selected;
        do_make(p, selected, &undo[depth]);
        if (least == 10000) break;
    }
    for (d = depth; d >= 0; --d) undo_move(p, moves[d], &undo[d]);
    while (depth > 0) {
        if (gain[depth] > -gain[depth - 1]) gain[depth - 1] = -gain[depth];
        --depth;
    }
    *score = gain[0];
    return !skip;
}

static void see_flip(Pos *p) {
    i16 sq, pc;
    Pos q = *p;
    for (sq = 0; sq < 128; sq = (sq + 9) & ~8) {
        pc = q.board[sq]; p->board[0x77 - sq] = pc ? pc ^ 8 : EMPTY;
    }
    p->side ^= 1;
    p->ks[0] = 0x77 - q.ks[1]; p->ks[1] = 0x77 - q.ks[0];
    if (q.ep >= 0) p->ep = 0x77 - q.ep;
}

int see_selftest(void) {
    static Pos p, before;
    static u16 list[256], legal_list[256];
    i16 i, flip, fails = 0;
    i32 oracle_cases = 0, restoration_cases = 0, threshold_cases = 0;
    i16 old_active = nnue_active, old_enabled = nnue_enabled;
    u16 rng = 19317;
    nnue_active = 0;
    /* A pinned rook cannot leave the e-file to recapture on d5. */
    parse_fen(&p,"4k3/8/8/3pr3/2Q5/8/8/K3R3 w - - 0 1"); before = p;
    if (!see_ge(&p,MK(0x43,0x32,0,0),0) || memcmp(&p,&before,sizeof p)) ++fails;
    ++restoration_cases;
    for (i = 0; i < (i16)(sizeof see_cases / sizeof see_cases[0]); ++i) {
        for (flip = 0; flip < 2; ++flip) {
            u16 m;
            i16 got;
            parse_fen(&p, see_cases[i].fen);
            if (flip) see_flip(&p);
            m = MK(flip ? 0x77-see_cases[i].to : see_cases[i].to,
                   flip ? 0x77-see_cases[i].from : see_cases[i].from,see_cases[i].flags,0);
            before = p; got = see_ge(&p, m, 0);
            if (got != see_cases[i].expected || memcmp(&p, &before, sizeof p)) {
                printf("SEE fixture %d flip=%d got=%d expected=%d\n",
                       i,flip,got,see_cases[i].expected); ++fails;
            }
            ++restoration_cases;
        }
    }
    for (i = 0; i < (i16)(sizeof see_threshold_cases / sizeof see_threshold_cases[0]); ++i) {
        for (flip = 0; flip < 2; ++flip) {
            const SeeThresholdCase *c = &see_threshold_cases[i];
            u16 m;
            i16 got;
            parse_fen(&p, c->fen);
            if (flip) see_flip(&p);
            m = MK(flip ? 0x77-c->to : c->to, flip ? 0x77-c->from : c->from,0,0);
            before = p; got = see_ge(&p,m,c->threshold);
            if (got != c->expected || memcmp(&p,&before,sizeof p)) {
                printf("SEE threshold fixture %d flip=%d got=%d expected=%d\n",
                       i,flip,got,c->expected); ++fails;
            }
            ++threshold_cases; ++restoration_cases;
        }
    }
    /* Deterministic legal playouts exercise crowded boards and state restore. */
    parse_fen(&p, bench_fens[0]);
    for (i = 0; i < 2000; ++i) {
        i16 j, n = gen_moves(&p, list), nlegal = 0, quiet_checked = 0;
        for (j = 0; j < n; ++j) {
            Undo u;
            u16 m = list[j];
            i16 legal, cap = p.board[mto(m)], got, score;
            do_make(&p, m, &u);
            legal = !is_attacked(&p, p.ks[p.side ^ 1], p.side);
            undo_move(&p, m, &u);
            if (!legal) continue;
            legal_list[nlegal++] = m;
            if (!cap && mfl(m) == 0 && quiet_checked++ >= 2) continue;
            before = p; got = see_ge(&p, m, 0);
            if (memcmp(&p, &before, sizeof p)) ++fails;
            ++restoration_cases;
            if (see_oracle(&p, m, &score)) {
                i16 delta;
                ++oracle_cases;
                if (got != (score >= 0)) {
                    printf("SEE oracle ply=%d move=%04X got=%d score=%d\n",i,m,got,score);
                    ++fails;
                }
                /* Exact integer boundaries against the independent full swap list. */
                for (delta = -1; delta <= 1; ++delta) {
                    i16 threshold = score + delta;
                    got = see_ge(&p,m,threshold);
                    if (got != (score >= threshold) || memcmp(&p,&before,sizeof p)) {
                        printf("SEE threshold oracle ply=%d move=%04X threshold=%d score=%d\n",
                               i,m,threshold,score); ++fails;
                    }
                    ++threshold_cases; ++restoration_cases;
                }
            }
            if (memcmp(&p, &before, sizeof p)) ++fails;
        }
        if (!nlegal || i % 80 == 79) parse_fen(&p, bench_fens[(i/80) % BENCH_N]);
        else {
            Undo u;
            rng ^= (u16)(rng << 7); rng ^= rng >> 9; rng ^= (u16)(rng << 8);
            do_make(&p, legal_list[rng % nlegal], &u);
        }
    }
    /* A losing capture is pruned before make; check evasions bypass SEE. */
#if defined(PROFILE) || defined(VCLOCK)
    nnue_enabled = 0; stop_now = 0; deadline = 0; vtime_mode = 0; g_sigs_n = 0;
    parse_fen(&p, see_cases[1].fen); before = p;
    c_qnodes = c_see = 0;     /* PROFILE alone does not reset these in vclock_reset. */
    rep_reset(); vclock_reset(); qsearch(&p, -INF, INF, 0, 0, 1);
    if (c_qnodes != 1 || !c_see || rep_n || memcmp(&p,&before,sizeof p)) ++fails;
    parse_fen(&p,"7k/8/8/8/8/2p5/1p6/KQ6 w - - 0 1"); before = p;
    c_qnodes = c_see = 0;
    rep_reset(); vclock_reset(); qsearch(&p, -INF, INF, 0, 0, 1);
    if (c_see || c_qnodes < 2 || rep_n || memcmp(&p,&before,sizeof p)) ++fails;
#endif
#if defined(PROFILE) || defined(VCLOCK)
    /* Horizon nodes must behave exactly like direct quiescence, even with
       a deep exact TT entry. Cover captures, evasions and mate for every
       node type and for negative null-move depths. The root is counted like
       any other node now, so a horizon root adds one alphabeta entry on top
       of the quiescence tree. */
    {
        static const char *horizon_fens[] = {
            "r6k/8/8/8/3Q4/8/8/1K6 w - - 0 1",
            "7k/8/8/8/8/2p5/1p6/KQ6 w - - 0 1",
            "8/8/8/8/8/2k5/1q6/K7 w - - 0 1"
        };
        i16 fixture, hd, nt;
        nnue_enabled = 0; stop_now = 0; deadline = 0; vtime_mode = 0; g_sigs_n = 0;
        for (fixture = 0; fixture < 3; ++fixture) {
            Score expected, got;
            i32 expected_nodes;
            parse_fen(&p,horizon_fens[fixture]); before = p;
            tt_clear(); tt_store(&p,0,10,10000,TT_EXACT,0,0,0);
            rep_reset(); vclock_reset(); nodes_search = 0;
            expected = qsearch(&p,-INF,INF,0,0,MAX_QDEPTH);
            expected_nodes = nodes_search;
            for (hd = -1; hd <= 0; ++hd) for (nt = NODE_PV; nt <= NODE_ALL; ++nt) {
                rep_reset(); vclock_reset(); nodes_search = 0;
                c_anodes = c_qnodes = c_tt_probe = c_tt_store = 0;
                pv_len[0] = 3;
                got = alphabeta(&p,hd,-INF,INF,0,0,(NodeType)nt);
                if (got != expected || nodes_search != expected_nodes + 1 ||
                    c_anodes != 1 || c_qnodes != expected_nodes ||
                    c_tt_probe || c_tt_store ||
                    pv_len[0] || rep_n || memcmp(&p,&before,sizeof p)) {
                    printf("Horizon integration failed fixture=%d depth=%d type=%d\n",
                           fixture,hd,nt); ++fails;
                }
            }
        }
    }
#endif
    /* Exercise interior-node pruning and the forcing-move and PV safeguards.
       Positive ply selects the staged picker rather than the prepared root list. */
    nnue_enabled = 0; stop_now = 0; deadline = 0; vtime_mode = 0; g_sigs_n = 0;
    parse_fen(&p,"r6k/8/8/8/3Q4/8/8/1K6 w - - 0 1"); before = p;
    {
        i16 nt;
        Score score, cut_score = 0;
        i32 cut_nodes = 0;
        /* Window width alone must not enable SEE at a PV node. Cut and all
           should search identically while their pruning gates are shared. */
        for (nt = NODE_PV; nt <= NODE_ALL; ++nt) {
            rep_reset(); tt_clear(); nodes_search = 0;
            memset(killers,0,sizeof killers); memset(qhist,0,sizeof qhist);
            /* Keep the static deficit small enough to reach the SEE path. */
            tt_store(&p,MK(0x02,0x01,0,0),0,0,TT_UPPER,0,1400,1);
            st_pvs_tries = st_pvs_prunes = st_pvs_checks_kept = 0;
            score = alphabeta(&p,1,1500,1501,1,0,(NodeType)nt);
            if ((nt == NODE_PV ? st_pvs_tries != 0 :
                 !st_pvs_tries || !st_pvs_prunes || !st_pvs_checks_kept) ||
                rep_n || memcmp(&p,&before,sizeof p)) {
                printf("SEE node-type integration failed type=%d\n",nt); ++fails;
            }
            if (nt == NODE_CUT) { cut_score = score; cut_nodes = nodes_search; }
            if (nt == NODE_ALL && (score != cut_score || nodes_search != cut_nodes)) ++fails;
        }
    }
    rep_reset(); tt_clear(); st_pvs_tries = 0;
    alphabeta(&p,1,-INF,INF,1,0,NODE_PV);
    if (st_pvs_tries || rep_n || memcmp(&p,&before,sizeof p)) ++fails;
    parse_fen(&p,"7k/8/8/8/8/2p5/1p6/KQ6 w - - 0 1"); before = p;
    rep_reset(); tt_clear(); st_pvs_tries = 0;
    alphabeta(&p,1,1500,1501,1,0,NODE_CUT);
    if (st_pvs_tries || rep_n || memcmp(&p,&before,sizeof p)) ++fails;
    parse_fen(&p,"8/8/8/8/8/1qk5/8/K7 w - - 0 1"); before = p;
    rep_reset(); tt_clear(); st_pvs_tries = 0;
    if (alphabeta(&p,1,1500,1501,1,0,NODE_CUT) != 0 || st_pvs_tries || rep_n ||
        memcmp(&p,&before,sizeof p)) ++fails;
    parse_fen(&p,"8/8/8/8/8/2k5/1q6/K7 w - - 0 1"); before = p;
    rep_reset(); tt_clear(); st_pvs_tries = 0;
    if (alphabeta(&p,1,1500,1501,1,0,NODE_CUT) != -(MATE - 1) || st_pvs_tries || rep_n ||
        memcmp(&p,&before,sizeof p)) ++fails;
    /* An upper or exact search result can veto RFP at the next two depths.
       Pawn-only material keeps a null probe from hiding the distinction. */
    parse_fen(&p,"4k3/8/8/8/8/8/4P3/4K3 w - - 0 1"); before = p;
    {
        i16 d, flag;
        for (d = 2; d <= 4; d++) for (flag = TT_EXACT; flag <= TT_UPPER; flag++) {
            i16 should_search = d <= 3 && flag != TT_LOWER;
            rep_reset(); tt_clear(); nodes_search = 0;
            tt_store(&p,MK(0x24,0x14,0,0),1,0,flag,1,1600,1);
            alphabeta(&p,d,100,101,1,0,NODE_CUT);
            if ((nodes_search > 1) != should_search || rep_n || memcmp(&p,&before,sizeof p)) {
                printf("RFP TT guard failed depth=%d flag=%d\n",d,flag); ++fails;
            }
        }
    }
    /* Full make covers pins, discovered checks, direct pawn and knight checks,
       and ordinary moves with castling and EP state to restore. */
    {
        static const char *probe_fens[] = {
            "4r2k/8/8/8/8/8/4R3/4K3 w - - 0 1",
            "k7/8/8/8/8/8/K7/R7 w - - 0 1",
            "8/8/5k2/8/4P3/8/8/K7 w - - 0 1",
            "7k/8/8/4p3/8/5K2/8/8 b - - 0 1",
            "8/7k/8/8/6N1/8/8/K7 w - - 0 1",
            "r3k2r/8/8/3pP3/8/8/8/R3K2R w KQkq d6 0 1"
        };
        i16 f, j, seen[3] = {0, 0, 0};
        u16 *moves = movebuf[0];
        for (f = 0; f < (i16)(sizeof probe_fens / sizeof probe_fens[0]); f++) {
            i16 n, us;
            parse_fen(&p, probe_fens[f]); before = p;
            us = p.side;
            n = gen_moves(&p, moves);
            for (j = 0; j < n; j++) {
                Undo u;
                i16 actual, expected;
                u16 m = moves[j];
                if (mfl(m)) continue;
                actual = pruning_probe(&p, m, p.board[mfrom(m)], p.board[mto(m)]);
                if (memcmp(&p, &before, sizeof p)) {
                    ++fails;
                    p = before;
                }
                do_make(&p, m, &u);
                expected = is_attacked(&p, p.ks[us], us ^ 1) ? -1 :
                           is_attacked(&p, p.ks[us ^ 1], us);
                undo_move(&p, m, &u);
                seen[expected + 1]++;
                if (actual != expected) {
                    printf("Pruning probe differs from full make: fixture=%d move=%04X\n",
                           f, (unsigned)m);
                    ++fails;
                }
            }
        }
        if (!seen[0] || !seen[1] || !seen[2]) ++fails;
    }
    nnue_enabled = old_enabled; nnue_active = old_active;
    printf("SEE selftest: fixtures=%d oracle=%ld threshold=%ld restoration=%ld failures=%d\n",
           (int)(1+2*sizeof see_cases/sizeof see_cases[0]),(long)oracle_cases,
           (long)threshold_cases,(long)restoration_cases,fails);
    return fails != 0;
}

int see_microbench(void) {
    static Pos p;
    i16 phase, i;
    volatile i16 sink = 0;
    nnue_active = 0;
    /* One capture, one early return and the quiet/threshold paths used by PVS. */
    for (phase = -1; phase < 7; ++phase) {
        clock_t begin, end;
        i16 c = phase < 0 ? 0 : phase, threshold = 0;
        u16 m;
        if (phase < 2) {
            c = phase == 1 ? 2 : 1;
            m = MK(see_cases[c].to,see_cases[c].from,see_cases[c].flags,0);
            parse_fen(&p,see_cases[c].fen);
        } else {
            c = phase + 1;
            m = MK(see_threshold_cases[c].to,see_threshold_cases[c].from,0,0);
            threshold = see_threshold_cases[c].threshold;
            parse_fen(&p,see_threshold_cases[c].fen);
        }
        vclock_reset();
        begin = engine_clock();
        for (i = 0; i < 4000; ++i) {
            if (phase < 0) sink ^= 1;
            else sink ^= see_ge(&p,m,threshold);
        }
        end = engine_clock();
        printf("seemicro phase=%d calls=4000 ticks=%ld hz=%ld sink=%d",
               phase,(long)(end-begin),(long)CLOCKS_PER_SEC,sink);
#if defined(PROFILE) || defined(VCLOCK)
        printf(" see=%ld steps=%ld attacks=%ld",(long)c_see,(long)c_see_step,(long)c_isattacked);
#endif
        printf("\n");
    }
    return 0;
}
