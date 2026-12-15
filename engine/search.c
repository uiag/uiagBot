/*
 * search.c -- iterative deepening PVS search.
 *
 * Features: aspiration windows centred on a running score average, a
 * transposition table with bound flags, quiescence search with SEE pruning,
 * staged move ordering (TT move, SEE-split captures with capture history,
 * killers, counter move, main and continuation history), null move pruning
 * with verification, reverse futility, razoring, ProbCut, futility and late
 * move pruning, SEE pruning, late move reductions in 1/1024 of a ply,
 * singular extensions up to triple, internal iterative reduction, mate
 * distance pruning, upcoming-repetition detection, four correction histories,
 * node-effort time management, and Lazy SMP with a vote over the threads.
 *
 * Every constant the search compares against lives in tune.h, so the margins
 * can be measured and retuned without touching this file.
 */
#include "ce.h"
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif

#define MAX_THREADS 64

volatile int g_stop = 0;
volatile int g_searchStarted = 0;
int g_threadCount = 1;
int g_showInfo = 0;
int g_multiPV = 1;

static Thread *Threads[MAX_THREADS];
static int ThreadsAllocated = 0;

static SearchLimits Limits;
static int64_t StartTime, OptimumTime, MaximumTime;
/* The end-of-iteration time factor, kept from the last completed iteration so
 * that the in-iteration soft check (TmSoftInIter) uses the same deadline the
 * between-iterations check would have applied. */
static double TimeFactor = 1.0;
static int64_t LimitNodes;
static int RootPly;
static int RootSide;   /* the side to move at the root, for re-timing */

/* ------------------------------------------------------------------ */
/* time                                                                */
/* ------------------------------------------------------------------ */

int64_t now_ms(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq;
    LARGE_INTEGER c;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    /* split the division so that counter * 1000 cannot overflow */
    int64_t f = freq.QuadPart;
    return (c.QuadPart / f) * 1000 + ((c.QuadPart % f) * 1000) / f;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

static int64_t elapsed(void) { return now_ms() - StartTime; }

static void init_time(const SearchLimits *lim, int side, int ply) {
    StartTime = now_ms();
    LimitNodes = lim->nodes;
    /* Belongs to this search, not the last one: the first iteration has no
     * factor of its own yet, and inheriting the previous move's would apply a
     * stale deadline to the one in front of us. */
    TimeFactor = 1.0;

    if (lim->movetime > 0) {
        OptimumTime = MaximumTime = lim->movetime - MoveOverhead;
        if (OptimumTime < 1) OptimumTime = MaximumTime = 1;
        return;
    }
    int64_t time = side == WHITE ? lim->wtime : lim->btime;
    int64_t inc  = side == WHITE ? lim->winc  : lim->binc;
    if (time <= 0 && inc <= 0) {
        OptimumTime = MaximumTime = 0;   /* infinite / depth-limited */
        return;
    }

    int mtg = lim->movestogo ? (lim->movestogo < 50 ? lim->movestogo : 50) : 50;
    int64_t timeLeft = time + inc * (mtg - 1) - MoveOverhead * (2 + mtg);
    if (timeLeft < 1) timeLeft = 1;

    double optScale, maxScale;
    double maxCap = (double)TmMaxCap / 100.0;
    if (!lim->movestogo) {
        double a = (double)TmOptBase / 10000.0
                 + pow((double)ply + 3.0, (double)TmOptPlyExp / 100.0)
                   * (double)TmOptPlyMult / 10000.0;
        double b = (double)TmOptFrac / 1000.0 * (double)time / (double)timeLeft;
        optScale = a < b ? a : b;
        maxScale = (double)TmMaxBase / 100.0 + (double)ply / (double)TmMaxPlyDiv;
        if (maxScale > maxCap) maxScale = maxCap;
    } else {
        double mtgOpt = (double)TmMtgOpt / 100.0;
        double a = mtgOpt / mtg;
        double b = mtgOpt * (double)time / (double)timeLeft;
        optScale = a < b ? a : b;
        maxScale = (double)TmMtgMaxBase / 100.0
                 + (double)TmMtgMaxMult / 100.0 * mtg;
        if (maxScale > maxCap) maxScale = maxCap;
    }

    OptimumTime = (int64_t)(optScale * (double)timeLeft);
    MaximumTime = (int64_t)(maxScale * (double)OptimumTime);

    /* Never put more than this share of the remaining clock into one move.
     * Without it a single long iteration late in a fast game can leave too
     * little behind to answer the next move, which costs the game on time. */
    int64_t cap = (int64_t)((double)TmClockCap / 100.0
                            * (double)(time - MoveOverhead));
    if (cap < 1) cap = 1;
    if (MaximumTime > cap) MaximumTime = cap;
    if (OptimumTime > MaximumTime) OptimumTime = MaximumTime;
    if (OptimumTime < 1) OptimumTime = 1;
}

/*
 * Hand an in-flight search a clock.
 *
 * A ponder search is started with `infinite` set, so it has no deadline and
 * the time-management block in thread_search is skipped.  When the opponent
 * plays the move that was predicted, the thinking already done is ours to
 * keep: the limits are replaced and the clock is restarted from now, so the
 * search carries on from the depth it has reached with a full move's time in
 * front of it.
 *
 * Called from the thread that drives the engine while the search threads are
 * running.  Every field written here is a naturally aligned scalar that the
 * search only reads, and `Limits.infinite` is cleared last, which is the one
 * ordering that matters: until it goes to zero no search thread consults a
 * deadline at all, so none of them can see a half-written one.
 */
void search_ponderhit(const SearchLimits *lim) {
    SearchLimits next = *lim;
    next.infinite = 0;
    int64_t keepNodes = Limits.nodes;

    Limits.wtime = next.wtime;
    Limits.btime = next.btime;
    Limits.winc = next.winc;
    Limits.binc = next.binc;
    Limits.movetime = next.movetime;
    Limits.movestogo = next.movestogo;
    Limits.depth = next.depth;
    Limits.nodes = next.nodes;

    init_time(&Limits, RootSide, RootPly);
    /* init_time resets the node limit from the new limits; a ponder search
     * that was given one keeps it. */
    if (next.nodes == 0 && keepNodes > 0) LimitNodes = keepNodes;

    /*
     * A zero clock means "no deadline" to init_time, which is right for a
     * depth- or node-limited search and catastrophic here: clearing
     * `infinite` below would leave a search with nothing at all to stop it.
     * A host that sends a ponder hit without a clock (or with a movetime the
     * hit did not carry over) gets a second rather than a hang.
     */
    if (MaximumTime <= 0 && Limits.depth == 0 && LimitNodes == 0) {
        OptimumTime = MaximumTime = 1000;
    }

    Limits.infinite = 0;
}

/* ------------------------------------------------------------------ */
/* tables                                                              */
/* ------------------------------------------------------------------ */

/* Reductions are held in 1/1024 of a ply: the window-dependent term below is
 * a fraction of a ply and rounding it away costs most of its effect. */
static int LmrQuiet1024[64][64];
static int LmrNoisy1024[64][64];

static void build_lmr_tables(void) {
    for (int d = 1; d < 64; d++)
        for (int m = 1; m < 64; m++) {
            double lg = log((double)d) * log((double)m);
            LmrQuiet1024[d][m] = (int)(1024.0 * lg / ((double)LmrQuietDiv / 100.0));
            LmrNoisy1024[d][m] = (int)(1024.0 * lg / ((double)LmrNoisyDiv / 100.0));
        }
}

void tune_changed(void) { build_lmr_tables(); eval_tune_changed(); }

void search_init(void) {
    static int done = 0;
    if (done) return;
    done = 1;
    eval_init();
    pos_init_zobrist();
    build_lmr_tables();
}

/* ------------------------------------------------------------------ */
/* score <-> tt conversion                                             */
/* ------------------------------------------------------------------ */

static inline int score_to_tt(int v, int ply) {
    if (v >= VALUE_MATE_IN_MAX_PLY) return v + ply;
    if (v <= VALUE_MATED_IN_MAX_PLY) return v - ply;
    return v;
}
static inline int score_from_tt(int v, int ply) {
    if (v == VALUE_NONE) return VALUE_NONE;
    if (v >= VALUE_MATE_IN_MAX_PLY) return v - ply;
    if (v <= VALUE_MATED_IN_MAX_PLY) return v + ply;
    return v;
}

/* ------------------------------------------------------------------ */
/* history                                                             */
/* ------------------------------------------------------------------ */

#define HIST_MAX      16384
#define CAPT_HIST_MAX 10692
#define CORR_GRAIN    256
#define CORR_MAX      8192

/*
 * The butterfly table, indexed also by whether the move's two squares are
 * attacked by the opponent.  The same from/to pair means something different
 * when the piece is fleeing an attack, or walking into one, from what it means
 * on a quiet board.  With MainHistThreat off both indices are 0 and the table
 * is the old one.
 */
#define MAIN_HIST(th, ss, c, m)                                         \
    ((th)->mainHist[c][(int)(((ss)->threats >> move_from(m)) & 1)]     \
                      [(int)(((ss)->threats >> move_to(m)) & 1)]       \
                      [move_from(m)][move_to(m)])

/*
 * What the side not to move attacks, built up by the value of the attacker:
 * byLesser[pt] is every square attacked by a piece worth less than pt (pawns
 * for a minor, pawns and minors for a rook, everything but the queen for a
 * queen), which is what ThreatOrder reads; adding the queen and the king gives
 * every attacked square, the history index.  One pass serves both.
 */
static void enemy_attacks(const Position *pos, SearchStack *ss) {
    int them = !pos->side;
    U64 occ = pos->occ, b;
    U64 t = pawn_attacks_bb(them, pieces_cp(pos, them, PAWN));
    ss->byLesser[KNIGHT] = ss->byLesser[BISHOP] = t;
    b = pieces_cp(pos, them, KNIGHT);
    while (b) t |= KnightAttacksBB[pop_lsb(&b)];
    b = pieces_cp(pos, them, BISHOP);
    while (b) t |= bishop_attacks(pop_lsb(&b), occ);
    ss->byLesser[ROOK] = t;
    b = pieces_cp(pos, them, ROOK);
    while (b) t |= rook_attacks(pop_lsb(&b), occ);
    ss->byLesser[QUEEN] = t;
    b = pieces_cp(pos, them, QUEEN);
    while (b) t |= queen_attacks(pop_lsb(&b), occ);
    t |= KingAttacksBB[lsb(pieces_cp(pos, them, KING))];
    ss->threats = MainHistThreat ? t : 0;
}

/* Make ss->threats valid for MAIN_HIST.  Computed the first time a node reads
 * or writes the butterfly table, so the many nodes that return before any
 * quiet move is considered never pay for the attack map. */
static inline void need_threats(const Position *pos, SearchStack *ss) {
    if (!ss->threatsValid) {
        enemy_attacks(pos, ss);
        ss->threatsValid = 1;
    }
}

/* Node entry: nothing computed yet, unless nothing will ever ask. */
static inline void reset_threats(SearchStack *ss) {
    ss->threats = 0;
    ss->threatsValid = !MainHistThreat && !ThreatOrder;
}

static inline void hist_bump(int16_t *v, int bonus, int limit) {
    int b = bonus;
    if (b > limit) b = limit;
    if (b < -limit) b = -limit;
    *v += (int16_t)(b - (int)(*v) * (b < 0 ? -b : b) / limit);
}

static int stat_bonus(int depth) {
    int b = 16 * depth * depth + 32 * depth;
    return b > 1500 ? 1500 : b;
}

/*
 * Correction history.  Four keys over four subsets of the material: the
 * static evaluation is wrong for structural reasons, and those reasons
 * survive for as long as the structure does.  Summing several coarse views of
 * the position is much steadier than one fine one, which is the whole point:
 * a static evaluation that stops moving between iterations is a search whose
 * score stops moving.
 */
static int corr_value(const Thread *th, const Position *pos) {
    int c = pos->side;
    int pawn  = th->pawnCorrHist[c][pos->pawnKey & CORR_MASK];
    int minor = th->minorCorrHist[c][pos->minorKey & CORR_MASK];
    int major = th->majorCorrHist[c][pos->majorKey & CORR_MASK];
    int npw   = th->nonPawnCorrHist[WHITE][c][pos->nonPawnKey[WHITE] & CORR_MASK];
    int npb   = th->nonPawnCorrHist[BLACK][c][pos->nonPawnKey[BLACK] & CORR_MASK];

    int v = CorrWPawn * pawn + CorrWMinor * minor + CorrWMajor * major
          + CorrWNonPawn * (npw + npb);
    return v / (256 * CORR_GRAIN);
}

/* The five entries corr_value will read at the child, fetched while the move
 * is still being made rather than when the evaluation asks for them. */
static inline void corr_prefetch(const Thread *th, const Position *pos) {
    int c = pos->side;
    __builtin_prefetch(&th->pawnCorrHist[c][pos->pawnKey & CORR_MASK]);
    __builtin_prefetch(&th->minorCorrHist[c][pos->minorKey & CORR_MASK]);
    __builtin_prefetch(&th->majorCorrHist[c][pos->majorKey & CORR_MASK]);
    __builtin_prefetch(&th->nonPawnCorrHist[WHITE][c][pos->nonPawnKey[WHITE] & CORR_MASK]);
    __builtin_prefetch(&th->nonPawnCorrHist[BLACK][c][pos->nonPawnKey[BLACK] & CORR_MASK]);
}

static void corr_bump(int16_t *e, int w, int diff) {
    int newv = ((int)(*e) * (256 - w) + diff * CORR_GRAIN * w) / 256;
    if (newv > CORR_MAX) newv = CORR_MAX;
    if (newv < -CORR_MAX) newv = -CORR_MAX;
    *e = (int16_t)newv;
}

static void corr_update(Thread *th, const Position *pos, int depth, int diff) {
    int c = pos->side;
    int w = depth + 1;
    if (w > 16) w = 16;
    corr_bump(&th->pawnCorrHist[c][pos->pawnKey & CORR_MASK], w, diff);
    corr_bump(&th->minorCorrHist[c][pos->minorKey & CORR_MASK], w, diff);
    corr_bump(&th->majorCorrHist[c][pos->majorKey & CORR_MASK], w, diff);
    corr_bump(&th->nonPawnCorrHist[WHITE][c][pos->nonPawnKey[WHITE] & CORR_MASK], w, diff);
    corr_bump(&th->nonPawnCorrHist[BLACK][c][pos->nonPawnKey[BLACK] & CORR_MASK], w, diff);
}

/* Keep a corrected evaluation out of the mate and tablebase ranges, where the
 * search reads an exact meaning into the number. */
static inline int corrected_eval(const Thread *th, const Position *pos, int raw) {
    int v = raw + corr_value(th, pos);
    if (v > VALUE_TB_WIN - 1) v = VALUE_TB_WIN - 1;
    if (v < -(VALUE_TB_WIN - 1)) v = -(VALUE_TB_WIN - 1);
    return v;
}

static void update_cont_hist(SearchStack *ss, int pc, int to, int bonus) {
    /* Ply 3 was missing; it is worth less than its neighbours because the
     * reply to the reply to our move is only loosely ours to shape, which is
     * why it carries a quarter of the weight rather than a third. */
    static const int Offsets[5] = { 1, 2, 3, 4, 6 };
    static const int Weights[5] = { 100, 75, 25, 40, 30 };
    for (int i = 0; i < 5; i++) {
        SearchStack *prev = ss - Offsets[i];
        /* beyond two plies the line is not comparable when we are in check */
        if (ss->inCheck && Offsets[i] > 2) break;
        if (prev->move == MOVE_NONE || prev->move == MOVE_NULL) continue;
        hist_bump(&prev->contHist[pc * 64 + to], bonus * Weights[i] / 100, HIST_MAX);
    }
}

static void update_quiet_stats(Thread *th, SearchStack *ss, const Position *pos,
                               Move best, int depth,
                               Move *quiets, int quietCount) {
    int us = pos->side;
    int bonus = stat_bonus(depth);
    int pc = pos->board[move_from(best)];
    int16_t *pawnHist = &th->pawnHist[pos->pawnKey & PAWN_HIST_MASK][0][0];

    if (ss->killers[0] != best) {
        ss->killers[1] = ss->killers[0];
        ss->killers[0] = best;
    }
    need_threats(pos, ss);
    hist_bump(&MAIN_HIST(th, ss, us, best), bonus, HIST_MAX);
    update_cont_hist(ss, pc, move_to(best), bonus);
    if (PawnHistWeight) hist_bump(&pawnHist[pc * 64 + move_to(best)], bonus, HIST_MAX);

    if ((ss - 1)->move != MOVE_NONE && (ss - 1)->move != MOVE_NULL) {
        int prevPc = (ss - 1)->movedPiece;
        if (prevPc != NO_PIECE)
            th->counterMove[prevPc][move_to((ss - 1)->move)] = best;
    }

    for (int i = 0; i < quietCount; i++) {
        Move m = quiets[i];
        if (m == best) continue;
        int p = pos->board[move_from(m)];
        hist_bump(&MAIN_HIST(th, ss, us, m), -bonus, HIST_MAX);
        update_cont_hist(ss, p, move_to(m), -bonus);
        if (PawnHistWeight) hist_bump(&pawnHist[p * 64 + move_to(m)], -bonus, HIST_MAX);
    }
}

static int captured_type(const Position *pos, Move m) {
    if (move_type(m) == MT_EP) return PAWN;
    int pc = pos->board[move_to(m)];
    return pc == NO_PIECE ? PAWN : piece_type(pc);
}

static void update_capture_stats(Thread *th, const Position *pos, Move best, int depth,
                                 Move *caps, int capCount) {
    int bonus = stat_bonus(depth);
    if (pos_is_capture(pos, best)) {
        int pc = pos->board[move_from(best)];
        hist_bump(&th->captHist[pc][move_to(best)][captured_type(pos, best)],
                  bonus, CAPT_HIST_MAX);
    }
    for (int i = 0; i < capCount; i++) {
        Move m = caps[i];
        if (m == best) continue;
        int pc = pos->board[move_from(m)];
        hist_bump(&th->captHist[pc][move_to(m)][captured_type(pos, m)],
                  -bonus, CAPT_HIST_MAX);
    }
}

/* ------------------------------------------------------------------ */
/* principal variation                                                 */
/* ------------------------------------------------------------------ */

static void update_pv(Move *pv, Move m, const Move *child) {
    *pv++ = m;
    while (*child != MOVE_NONE) *pv++ = *child++;
    *pv = MOVE_NONE;
}

/* ------------------------------------------------------------------ */
/* move picker                                                         */
/* ------------------------------------------------------------------ */

enum {
    MP_MAIN, MP_QSEARCH, MP_PROBCUT
};

enum {
    ST_TT, ST_GEN_NOISY, ST_GOOD_NOISY, ST_GEN_QUIET, ST_QUIET, ST_BAD_NOISY,
    ST_EV_TT, ST_EV_GEN, ST_EV_ALL,
    ST_QS_TT, ST_QS_GEN, ST_QS_NOISY, ST_QS_CHECK_GEN, ST_QS_CHECKS,
    ST_PC_TT, ST_PC_GEN, ST_PC_NOISY,
    ST_END
};

typedef struct {
    const Position *pos;
    Thread *th;
    SearchStack *ss;
    Move ttMove;
    int stage;
    int skipQuiets;
    int wantChecks;      /* quiescence: also try quiet moves that give check */
    int threshold;
    Move moves[MAX_MOVES];
    int scores[MAX_MOVES];
    int size, idx;
    Move bad[MAX_MOVES];
    int badScores[MAX_MOVES];
    int badSize, badIdx;
} MovePicker;

static int mp_tt_ok(const Position *pos, Move m) {
    return m != MOVE_NONE && pos_pseudo_legal(pos, m) && pos_legal(pos, m);
}

static void mp_init(MovePicker *mp, const Position *pos, Thread *th, SearchStack *ss,
                    Move ttMove, int type, int threshold, int wantChecks) {
    mp->pos = pos;
    mp->th = th;
    mp->ss = ss;
    mp->size = mp->idx = mp->badSize = mp->badIdx = 0;
    mp->skipQuiets = 0;
    mp->wantChecks = wantChecks;
    mp->threshold = threshold;
    mp->ttMove = mp_tt_ok(pos, ttMove) ? ttMove : MOVE_NONE;

    if (type == MP_PROBCUT) {
        if (mp->ttMove != MOVE_NONE
            && (!pos_is_capture(pos, mp->ttMove)
                || !pos_see_ge(pos, mp->ttMove, threshold)))
            mp->ttMove = MOVE_NONE;
        mp->stage = ST_PC_TT;
    } else if (pos->checkers) {
        mp->stage = ST_EV_TT;
    } else if (type == MP_QSEARCH) {
        if (mp->ttMove != MOVE_NONE && !pos_is_capture(pos, mp->ttMove)
            && move_type(mp->ttMove) != MT_PROMO)
            mp->ttMove = MOVE_NONE;
        mp->stage = ST_QS_TT;
    } else {
        mp->stage = ST_TT;
    }
}

static void score_noisy(MovePicker *mp) {
    const Position *pos = mp->pos;
    /* A capture that also checks is two threats at once, and the reply has
     * to answer the check first.  Direct checks only; CaptCheckBonus = 0
     * leaves the ordering as it was. */
    U64 checkSq[PIECE_TYPE_NB];
    if (CaptCheckBonus) pos_check_squares(pos, checkSq);
    for (int i = 0; i < mp->size; i++) {
        Move m = mp->moves[i];
        int pc = pos->board[move_from(m)];
        int victim = captured_type(pos, m);
        /* The victim has to stay the senior term.  At CaptHistDiv = 1 it is
         * not: 8 * SeeValue spans 800 to 7800 while the history is clamped to
         * +/-10692, so a pawn capture that has been working sorts above a
         * queen capture that has not been tried. */
        int s = 8 * SeeValue[victim]
              + mp->th->captHist[pc][move_to(m)][victim] / CaptHistDiv;
        if (move_type(m) == MT_PROMO)
            s += move_promo(m) == QUEEN ? 8 * SeeValue[QUEEN] : -8 * SeeValue[QUEEN];
        if (CaptCheckBonus && (checkSq[piece_type(pc)] & bb_of(move_to(m))))
            s += CaptCheckBonus;
        mp->scores[i] = s;
    }
}

static void score_quiet(MovePicker *mp) {
    const Position *pos = mp->pos;
    SearchStack *ss = mp->ss;
    Thread *th = mp->th;
    int us = pos->side;
    const int16_t *pawnHist = &th->pawnHist[pos->pawnKey & PAWN_HIST_MASK][0][0];
    Move counter = MOVE_NONE;
    if ((ss - 1)->move != MOVE_NONE && (ss - 1)->move != MOVE_NULL
        && (ss - 1)->movedPiece != NO_PIECE)
        counter = th->counterMove[(ss - 1)->movedPiece][move_to((ss - 1)->move)];

    /*
     * Threats from cheaper pieces.  History knows which squares have worked
     * before; it does not know that the knight about to be moved is attacked
     * by a pawn right now, or that the square it is going to is.  A piece
     * attacked by something cheaper than itself is a piece that has to move,
     * and a square attacked by something cheaper is one it should not move
     * to.  byLesser[pt] is every square the enemy attacks with a piece worth
     * less than pt.
     */
    need_threats(pos, ss);
    const U64 *byLesser = ss->byLesser;
    U64 checkSq[PIECE_TYPE_NB] = { 0 };
    if (QuietCheckBonus) {
        int ksq = lsb(pieces_cp(pos, !us, KING));
        checkSq[PAWN]   = PawnAttacksBB[!us][ksq];
        checkSq[KNIGHT] = KnightAttacksBB[ksq];
        checkSq[BISHOP] = bishop_attacks(ksq, pos->occ);
        checkSq[ROOK]   = rook_attacks(ksq, pos->occ);
        checkSq[QUEEN]  = checkSq[BISHOP] | checkSq[ROOK];
    }

    for (int i = 0; i < mp->size; i++) {
        Move m = mp->moves[i];
        int from = move_from(m), to = move_to(m);
        int pc = pos->board[from];
        int s = MAIN_HIST(th, ss, us, m) * MainHistOrder / 64
              + 2 * (ss - 1)->contHist[pc * 64 + to]
              +     (ss - 2)->contHist[pc * 64 + to]
              +     (ss - 4)->contHist[pc * 64 + to] / 2;
        if (PawnHistWeight) s += pawnHist[pc * 64 + to] * PawnHistWeight / 128;
        if (ThreatOrder) {
            /* per piece type, in this table's units: history here spans about
             * 0.4 of Stockfish's, and these are Stockfish's weights scaled to
             * match before ThreatOrder (percent) is applied */
            static const int Weight[PIECE_TYPE_NB] = { 0, 58, 58, 102, 207, 0 };
            int pt = piece_type(pc);
            int v = (byLesser[pt] & bb_of(to)) ? -95
                  : (byLesser[pt] & bb_of(from)) ? 100 : 0;
            s += Weight[pt] * v * ThreatOrder / 100;
        }
        if (QuietCheckBonus && (checkSq[piece_type(pc)] & bb_of(to))
            && pos_see_ge(pos, m, -75))
            s += QuietCheckBonus;
        if (m == ss->killers[0]) s += 1 << 21;
        else if (m == ss->killers[1]) s += 1 << 20;
        else if (m == counter) s += 1 << 19;
        mp->scores[i] = s;
    }
}

static void score_evasions(MovePicker *mp) {
    const Position *pos = mp->pos;
    SearchStack *ss = mp->ss;
    int us = pos->side;
    need_threats(pos, ss);
    for (int i = 0; i < mp->size; i++) {
        Move m = mp->moves[i];
        int from = move_from(m), to = move_to(m);
        if (pos_is_capture(pos, m)) {
            mp->scores[i] = (1 << 24) + 8 * SeeValue[captured_type(pos, m)]
                          - piece_type(pos->board[from]);
        } else {
            int pc = pos->board[from];
            mp->scores[i] = MAIN_HIST(mp->th, ss, us, m)
                          + (ss - 1)->contHist[pc * 64 + to];
            if (m == ss->killers[0]) mp->scores[i] += 1 << 21;
        }
    }
}

static Move pick_best(Move *moves, int *scores, int *idx, int size) {
    int best = *idx;
    for (int i = *idx + 1; i < size; i++)
        if (scores[i] > scores[best]) best = i;
    Move m = moves[best];
    int s = scores[best];
    moves[best] = moves[*idx];
    scores[best] = scores[*idx];
    moves[*idx] = m;
    scores[*idx] = s;
    (*idx)++;
    return m;
}

static Move mp_next(MovePicker *mp) {
    const Position *pos = mp->pos;
    Move m;

    switch (mp->stage) {
        case ST_TT:
            mp->stage = ST_GEN_NOISY;
            if (mp->ttMove != MOVE_NONE) return mp->ttMove;
            /* fallthrough */
        case ST_GEN_NOISY:
            mp->size = gen_noisy(pos, mp->moves);
            mp->idx = 0;
            score_noisy(mp);
            mp->stage = ST_GOOD_NOISY;
            /* fallthrough */
        case ST_GOOD_NOISY:
            while (mp->idx < mp->size) {
                m = pick_best(mp->moves, mp->scores, &mp->idx, mp->size);
                if (m == mp->ttMove) continue;
                if (pos_see_ge(pos, m, -50)) return m;
                mp->bad[mp->badSize] = m;
                mp->badScores[mp->badSize++] = mp->scores[mp->idx - 1];
            }
            mp->stage = ST_GEN_QUIET;
            /* fallthrough */
        case ST_GEN_QUIET:
            if (!mp->skipQuiets) {
                mp->size = gen_quiet(pos, mp->moves);
                mp->idx = 0;
                score_quiet(mp);
            } else {
                mp->size = mp->idx = 0;
            }
            mp->stage = ST_QUIET;
            /* fallthrough */
        case ST_QUIET:
            if (!mp->skipQuiets)
                while (mp->idx < mp->size) {
                    m = pick_best(mp->moves, mp->scores, &mp->idx, mp->size);
                    if (m == mp->ttMove) continue;
                    return m;
                }
            mp->stage = ST_BAD_NOISY;
            /* fallthrough */
        case ST_BAD_NOISY:
            while (mp->badIdx < mp->badSize) {
                m = pick_best(mp->bad, mp->badScores, &mp->badIdx, mp->badSize);
                return m;
            }
            mp->stage = ST_END;
            return MOVE_NONE;

        case ST_EV_TT:
            mp->stage = ST_EV_GEN;
            if (mp->ttMove != MOVE_NONE) return mp->ttMove;
            /* fallthrough */
        case ST_EV_GEN:
            mp->size = gen_evasions(pos, mp->moves);
            mp->idx = 0;
            score_evasions(mp);
            mp->stage = ST_EV_ALL;
            /* fallthrough */
        case ST_EV_ALL:
            while (mp->idx < mp->size) {
                m = pick_best(mp->moves, mp->scores, &mp->idx, mp->size);
                if (m == mp->ttMove) continue;
                return m;
            }
            mp->stage = ST_END;
            return MOVE_NONE;

        case ST_QS_TT:
            mp->stage = ST_QS_GEN;
            if (mp->ttMove != MOVE_NONE) return mp->ttMove;
            /* fallthrough */
        case ST_QS_GEN:
            mp->size = gen_noisy(pos, mp->moves);
            mp->idx = 0;
            score_noisy(mp);
            mp->stage = ST_QS_NOISY;
            /* fallthrough */
        case ST_QS_NOISY:
            while (mp->idx < mp->size) {
                m = pick_best(mp->moves, mp->scores, &mp->idx, mp->size);
                if (m == mp->ttMove) continue;
                return m;
            }
            mp->stage = ST_QS_CHECK_GEN;
            /* fallthrough */
        case ST_QS_CHECK_GEN:
            if (!mp->wantChecks) { mp->stage = ST_END; return MOVE_NONE; }
            /* A quiet move that gives check is the one quiet move quiescence
             * cannot afford to ignore: it forces a reply, so the horizon is
             * not where the evaluation says it is.  Only at the first ply,
             * and only when it does not simply lose material. */
            {
                int n = gen_quiet(pos, mp->moves);
                int k = 0;
                for (int i = 0; i < n; i++) {
                    Move q = mp->moves[i];
                    if (q == mp->ttMove) continue;
                    if (!pos_gives_check(pos, q)) continue;
                    if (!pos_see_ge(pos, q, 0)) continue;
                    mp->moves[k++] = q;
                }
                mp->size = k;
                mp->idx = 0;
                score_quiet(mp);
            }
            mp->stage = ST_QS_CHECKS;
            /* fallthrough */
        case ST_QS_CHECKS:
            while (mp->idx < mp->size)
                return pick_best(mp->moves, mp->scores, &mp->idx, mp->size);
            mp->stage = ST_END;
            return MOVE_NONE;

        case ST_PC_TT:
            mp->stage = ST_PC_GEN;
            if (mp->ttMove != MOVE_NONE) return mp->ttMove;
            /* fallthrough */
        case ST_PC_GEN:
            mp->size = gen_noisy(pos, mp->moves);
            mp->idx = 0;
            score_noisy(mp);
            mp->stage = ST_PC_NOISY;
            /* fallthrough */
        case ST_PC_NOISY:
            while (mp->idx < mp->size) {
                m = pick_best(mp->moves, mp->scores, &mp->idx, mp->size);
                if (m == mp->ttMove) continue;
                if (pos_see_ge(pos, m, mp->threshold)) return m;
            }
            mp->stage = ST_END;
            return MOVE_NONE;

        default:
            return MOVE_NONE;
    }
}

/* ------------------------------------------------------------------ */
/* search                                                              */
/* ------------------------------------------------------------------ */

static int search_node(Thread *th, SearchStack *ss, int alpha, int beta, int depth,
                       int cutNode, int rootNode);
static int qsearch(Thread *th, SearchStack *ss, int alpha, int beta, int depth);

#ifdef CE_TIME_DEBUG
static int64_t DbgChecks, DbgStopSetAt, DbgLastIterEnd;
#endif

static void check_time(Thread *th) {
    if (th->id != 0 || g_stop) return;
#ifdef CE_TIME_DEBUG
    DbgChecks++;
#endif
    if (LimitNodes > 0) {
        int64_t total = 0;
        for (int i = 0; i < g_threadCount; i++) total += Threads[i]->nodes;
        if (total >= LimitNodes) { g_stop = 1; return; }
    }
    if (MaximumTime > 0 && !Limits.infinite && elapsed() >= MaximumTime) {
        g_stop = 1;
#ifdef CE_TIME_DEBUG
        DbgStopSetAt = elapsed();
#endif
    }
}

static int qsearch(Thread *th, SearchStack *ss, int alpha, int beta, int depth) {
    Position *pos = &th->pos;
    int ply = pos_ply(pos);
    int pvNode = beta - alpha > 1;

    th->nodes++;
    if ((th->nodes & 2047) == 0) check_time(th);
    if (g_stop) return VALUE_DRAW;

    if (ply > th->selDepth) th->selDepth = ply;
    if (pos_is_draw(pos)) return VALUE_DRAW;
    if (ply >= MAX_PLY - 2)
        return pos->checkers ? VALUE_DRAW : eval_position(pos);

    ss->inCheck = pos->checkers != 0;
    ss->moveCount = 0;
    if (pvNode) (ss + 1)->pvLine[0] = MOVE_NONE;
    /* only evasions read the butterfly table in quiescence */
    reset_threats(ss);

    int found;
    TTEntry *tte = tt_probe(pos->key, &found);
    int ttScore = found ? score_from_tt((int)tte->score, ply) : VALUE_NONE;
    int ttEval = found ? (int)tte->eval : VALUE_NONE;
    Move ttMove = found ? tte->move : MOVE_NONE;
    int ttBound = found ? tt_bound(tte) : BOUND_NONE;
    int ttPv = found ? tt_is_pv(tte) : 0;

    if (!pvNode && found && ttScore != VALUE_NONE
        && (ttBound & (ttScore >= beta ? BOUND_LOWER : BOUND_UPPER)))
        return ttScore;

    int bestScore, futilityBase, rawEval = VALUE_NONE;
    if (ss->inCheck) {
        bestScore = futilityBase = -VALUE_INFINITE;
        ss->staticEval = VALUE_NONE;
    } else {
        rawEval = ttEval != VALUE_NONE ? ttEval
                                       : eval_position_window(pos, alpha, beta);
        bestScore = corrected_eval(th, pos, rawEval);
        ss->staticEval = bestScore;

        if (ttScore != VALUE_NONE
            && (ttBound & (ttScore > bestScore ? BOUND_LOWER : BOUND_UPPER)))
            bestScore = ttScore;

        if (bestScore >= beta) {
            /* A stand-pat cutoff says only "at least beta"; the static
             * evaluation above it is an estimate, not a search result, so
             * report something between the two rather than all of it. */
            if (QsFailHighAvg && bestScore < VALUE_TB_WIN
                && bestScore > -VALUE_TB_WIN)
                bestScore = (bestScore + beta) / 2;
            if (!found)
                tt_store(tte, pos->key, score_to_tt(bestScore, ply), rawEval,
                         BOUND_LOWER, -4, MOVE_NONE, 0);
            return bestScore;
        }
        if (bestScore > alpha) alpha = bestScore;
        futilityBase = bestScore + QsFutilityMargin;
    }

    MovePicker mp;
    mp_init(&mp, pos, th, ss, ttMove, MP_QSEARCH, 0,
            QsChecks && depth == 0 && !ss->inCheck);

    Move bestMove = MOVE_NONE;
    Move m;
    int moveCount = 0;
    int prevSq = (ss - 1)->move != MOVE_NONE && (ss - 1)->move != MOVE_NULL
                 ? move_to((ss - 1)->move) : SQ_NONE;

    U64 checkSq[PIECE_TYPE_NB];
    int checkSqReady = 0;

    while ((m = mp_next(&mp)) != MOVE_NONE) {
        /* Every move the picker returns is legal already: the generators
         * filter their output and the table move is checked on entry.  Asking
         * again here was 2% of the engine's time for nothing. */
#ifdef CE_DEBUG
        if (!pos_legal(pos, m)) abort();
#endif
        moveCount++;

        int capture = pos_is_capture(pos, m);
        if (!checkSqReady) { pos_check_squares(pos, checkSq); checkSqReady = 1; }
        int givesCheck = pos_gives_check_cs(pos, m, checkSq);

        if (bestScore > VALUE_MATED_IN_MAX_PLY && !ss->inCheck) {
            /* futility: even winning the piece cannot raise alpha */
            if (!givesCheck && move_to(m) != prevSq && futilityBase > -VALUE_INFINITE
                && move_type(m) != MT_PROMO) {
                if (moveCount > 2) continue;
                int futility = futilityBase + SeeValue[captured_type(pos, m)];
                if (futility <= alpha) {
                    if (futility > bestScore) bestScore = futility;
                    continue;
                }
                if (futilityBase <= alpha && !pos_see_ge(pos, m, 1)) {
                    if (futilityBase > bestScore) bestScore = futilityBase;
                    continue;
                }
            }
            /* don't search losing captures */
            if (!pos_see_ge(pos, m, -QsSeeMargin)) continue;
        } else if (QsEvasionPrune && ss->inCheck && bestScore > VALUE_MATED_IN_MAX_PLY
                   && !capture && !givesCheck) {
            /*
             * In check, once one reply has been found that does not lose, a
             * further quiet evasion is only worth searching if it is not
             * simply bad.  Quiescence has no depth to spend on these, and
             * every one of them is a full node; a quiet move with a poor
             * continuation record, or one that drops material, is not where
             * the refutation of the check is going to be.
             */
            int pc = pos->board[move_from(m)];
            int h = (ss - 1)->contHist[pc * 64 + move_to(m)]
                  + (ss - 2)->contHist[pc * 64 + move_to(m)];
            if (h < QsEvasionHist) continue;
            if (!pos_see_ge(pos, m, -QsSeeMargin)) continue;
        }

        ss->move = m;
        ss->movedPiece = pos->board[move_from(m)];
        ss->contHist = &th->contHist[ss->movedPiece][move_to(m)][0];

        pos_do_move(pos, m);
        if (!TtPrefetchEarly) tt_prefetch(pos->key);
        if (CorrPrefetch) { corr_prefetch(th, pos); eval_prefetch(pos); }
        int score = -qsearch(th, ss + 1, -beta, -alpha, depth - 1);
        pos_undo_move(pos, m);

        if (g_stop) return VALUE_DRAW;

        if (score > bestScore) {
            bestScore = score;
            if (score > alpha) {
                bestMove = m;
                if (pvNode) update_pv(ss->pvLine, m, (ss + 1)->pvLine);
                if (score >= beta) break;
                alpha = score;
            }
        }
    }

    if (ss->inCheck && moveCount == 0)
        return -VALUE_MATE + ply;

    if (QsFailHighAvg && bestScore > beta && bestScore < VALUE_TB_WIN
        && bestScore > -VALUE_TB_WIN)
        bestScore = (bestScore + beta) / 2;

    tt_store(tte, pos->key, score_to_tt(bestScore, ply), rawEval,
             bestScore >= beta ? BOUND_LOWER : BOUND_UPPER, -4, bestMove, ttPv || pvNode);
    return bestScore;
}

static int search_node(Thread *th, SearchStack *ss, int alpha, int beta, int depth,
                       int cutNode, int rootNode) {
    Position *pos = &th->pos;
    int pvNode = beta - alpha > 1;
    int ply = pos_ply(pos);
    int us = pos->side;

    if (depth <= 0) return qsearch(th, ss, alpha, beta, 0);
    if (depth > MAX_PLY - 4) depth = MAX_PLY - 4;

    th->nodes++;
    if ((th->nodes & 2047) == 0) check_time(th);
    if (g_stop) return VALUE_DRAW;

    if (pvNode && ply > th->selDepth) th->selDepth = ply;

    ss->inCheck = pos->checkers != 0;
    ss->moveCount = 0;
    if (pvNode) ss->pvLine[0] = MOVE_NONE;
    (ss + 1)->excluded = MOVE_NONE;
    (ss + 1)->doubleExt = ss->doubleExt;
    (ss + 2)->killers[0] = (ss + 2)->killers[1] = MOVE_NONE;
    (ss + 2)->cutoffCnt = 0;
    int priorReduction = (ss - 1)->reduction;
    (ss + 1)->reduction = 0;

    if (!rootNode) {
        if (pos_is_draw(pos)) return VALUE_DRAW;
        if (ply >= MAX_PLY - 2)
            return ss->inCheck ? VALUE_DRAW : eval_position(pos);

        /* mate distance pruning */
        int mdAlpha = -VALUE_MATE + ply;
        int mdBeta = VALUE_MATE - ply - 1;
        if (mdAlpha > alpha) alpha = mdAlpha;
        if (mdBeta < beta) beta = mdBeta;
        if (alpha >= beta) return alpha;

        /* A draw is already on the table, so nothing below this node can be
         * worth less than one.  Raising alpha here prunes the whole losing
         * side of the tree -- and stops the engine walking into a repetition
         * it could have avoided. */
        if (UseCuckoo && !ss->excluded && pos->halfmove >= 3 && alpha < VALUE_DRAW
            && pos_has_game_cycle(pos, ply)) {
            alpha = VALUE_DRAW;
            if (alpha >= beta) return alpha;
        }
    }

    Move excluded = ss->excluded;
    U64 key = pos->key ^ (excluded ? 0x9D39247E33776D41ULL : 0);

    int found;
    TTEntry *tte = tt_probe(key, &found);
    int ttScore = found ? score_from_tt((int)tte->score, ply) : VALUE_NONE;
    int ttEval = found ? (int)tte->eval : VALUE_NONE;
    Move ttMove = rootNode ? th->rootMoves[th->pvIdx].move
                           : (found ? tte->move : MOVE_NONE);
    int ttDepth = found ? tt_depth(tte) : -6;
    int ttBound = found ? tt_bound(tte) : BOUND_NONE;
    int ttPv = pvNode || (found && tt_is_pv(tte));
    int ttCapture = ttMove != MOVE_NONE && pos_is_capture(pos, ttMove);
    ss->ttHit = found;
    /* An excluded search is this same position re-entered through the same
     * frame, and the child of the move that follows it reads this frame's
     * attack map: keep it. */
    if (!excluded) {
        reset_threats(ss);
    }

    if (!pvNode && !excluded && found && ttDepth >= depth && ttScore != VALUE_NONE
        && (ttBound & (ttScore >= beta ? BOUND_LOWER : BOUND_UPPER))) {
        if (ttMove != MOVE_NONE && ttScore >= beta && !ttCapture
            && pos_pseudo_legal(pos, ttMove) && pos_legal(pos, ttMove)) {
            int bonus = stat_bonus(depth);
            need_threats(pos, ss);
            hist_bump(&MAIN_HIST(th, ss, us, ttMove),
                      bonus, HIST_MAX);
            update_cont_hist(ss, pos->board[move_from(ttMove)], move_to(ttMove), bonus);
        }
        /* The opponent's move was one of the first they tried and it is
         * already known to fail here: mark it down where it was chosen. */
        if (EarlyRefute && ttScore >= beta && (ss - 1)->moveCount <= 3
            && (ss - 1)->move != MOVE_NONE && (ss - 1)->move != MOVE_NULL
            && (ss - 1)->movedPiece != NO_PIECE
            && pos_state(pos)->captured == NO_PIECE
            && move_type((ss - 1)->move) != MT_PROMO)
            update_cont_hist(ss - 1, (ss - 1)->movedPiece, move_to((ss - 1)->move),
                             -stat_bonus(depth + 1));
        if (pos->halfmove < 90) return ttScore;
    }

    /* ---- static evaluation ---- */
    int eval, rawEval;
    int improving = 0;

    if (ss->inCheck) {
        ss->staticEval = eval = rawEval = VALUE_NONE;
        goto moves_loop;
    } else if (excluded) {
        eval = ss->staticEval;
        rawEval = eval;
    } else {
        if (found && ttEval != VALUE_NONE) rawEval = ttEval;
        else {
            rawEval = eval_position_window(pos, alpha, beta);
            if (!found)
                tt_store(tte, key, VALUE_NONE, rawEval, BOUND_NONE, -6, MOVE_NONE, ttPv);
        }
        eval = ss->staticEval = corrected_eval(th, pos, rawEval);

        /*
         * The opponent's last move, judged by what it did to the static
         * evaluation.  (ss-1)->staticEval is the position before it from their
         * side and ss->staticEval the position after it from ours, so their
         * sum is how much the move cost them.  A quiet move that improved
         * their evaluation is worth trying again; one that made it worse is
         * not.  This is information the search already has at every node and
         * otherwise throws away.
         */
        if (EvalDiffHist && (ss - 1)->move != MOVE_NONE && (ss - 1)->move != MOVE_NULL
            && (ss - 1)->staticEval != VALUE_NONE
            && pos_state(pos)->captured == NO_PIECE
            && move_type((ss - 1)->move) != MT_PROMO) {
            int b = -EvalDiffHist * ((ss - 1)->staticEval + ss->staticEval);
            if (b < -2000) b = -2000;
            if (b > 1600) b = 1600;
            b += EvalDiffOffset;
            Move pm = (ss - 1)->move;
            hist_bump(&MAIN_HIST(th, ss - 1, !us, pm), b, HIST_MAX);
        }

        /* trust a TT score over the static eval when it is a usable bound */
        if (ttScore != VALUE_NONE
            && (ttBound & (ttScore > eval ? BOUND_LOWER : BOUND_UPPER)))
            eval = ttScore;
    }

    if (ss->staticEval != VALUE_NONE) {
        if ((ss - 2)->staticEval != VALUE_NONE)
            improving = ss->staticEval > (ss - 2)->staticEval;
        else if ((ss - 4)->staticEval != VALUE_NONE)
            improving = ss->staticEval > (ss - 4)->staticEval;
        else
            improving = 1;
    }

    /*
     * Hindsight.  This node was reached through a reduced search, and the
     * static evaluations either side of the move that led here say whether
     * the reduction was deserved.  If the move did not make the opponent's
     * position worse, a heavily reduced line gets a ply back; if both sides'
     * evaluations agree the position is comfortable for the side that moved,
     * a reduced line loses one more.
     */
    if (Hindsight && !excluded && !ss->inCheck && priorReduction > 0
        && (ss - 1)->staticEval != VALUE_NONE) {
        int sum = ss->staticEval + (ss - 1)->staticEval;
        if (priorReduction >= 3 && sum <= 2) depth++;
        if (depth >= 2 && sum > HindsightMargin) depth--;
    }

    if (!pvNode && !excluded && depth < RfpMaxDepth && eval < VALUE_TB_WIN) {
        /* reverse futility / static null move */
        if (eval - RfpMargin * (depth - improving) >= beta && eval >= beta)
            return (eval + beta) / 2;
    }

    /* Razoring.  The margin used to grow linearly, which made it both far too
     * wide to ever fire at depth 1 and too narrow to be safe at depth 6; the
     * quadratic form is the one that matches how much a quiet move can
     * plausibly be worth. */
    if (!pvNode && !excluded && depth <= RazorMaxDepth
        && eval + RazorBase + RazorMult * depth * depth < alpha) {
        int v = qsearch(th, ss, alpha - 1, alpha, 0);
        if (v < alpha) return v;
    }

    /* null move pruning */
    if (!pvNode && !excluded
        && (ss - 1)->move != MOVE_NULL
        && depth >= NmpMinDepth
        && eval >= beta
        && ss->staticEval >= beta - NmpMarginDepth * depth + NmpMargin
        && pos_non_pawn_pieces(pos, us) > 0
        && ply >= th->nmpMinPly
        && beta > VALUE_MATED_IN_MAX_PLY) {

        int ediv = (eval - beta) / NmpEvalDiv;
        int R = NmpBase + depth / NmpDepthDiv + (ediv < 3 ? ediv : 3);
        ss->move = MOVE_NULL;
        ss->movedPiece = NO_PIECE;
        ss->contHist = &th->contHist[NO_PIECE][0][0];

        pos_do_null(pos);
        int nullScore = -search_node(th, ss + 1, -beta, -beta + 1, depth - R, !cutNode, 0);
        pos_undo_null(pos);

        if (g_stop) return VALUE_DRAW;

        if (nullScore >= beta) {
            if (nullScore >= VALUE_MATE_IN_MAX_PLY) nullScore = beta;
            if (th->nmpMinPly || depth < NmpVerifyDepth) return nullScore;

            /* verification search at high depth */
            th->nmpMinPly = ply + 3 * (depth - R) / 4;
            int v = search_node(th, ss, beta - 1, beta, depth - R, 0, 0);
            th->nmpMinPly = 0;
            if (v >= beta) return nullScore;
        }
    }

    /* ProbCut */
    if (!pvNode && depth >= ProbcutMinDepth && !excluded
        && beta > VALUE_MATED_IN_MAX_PLY && beta < VALUE_TB_WIN) {
        int probcutBeta = beta + ProbcutMargin - ProbcutImproving * improving;
        if (!(found && ttDepth >= depth - 3 && ttScore != VALUE_NONE
              && ttScore < probcutBeta)) {
            MovePicker mp;
            mp_init(&mp, pos, th, ss, ttMove, MP_PROBCUT,
                    probcutBeta - ss->staticEval, 0);
            Move m;
            while ((m = mp_next(&mp)) != MOVE_NONE) {
                if (m == excluded) continue;
#ifdef CE_DEBUG
                if (!pos_legal(pos, m)) abort();
#endif
                ss->move = m;
                ss->movedPiece = pos->board[move_from(m)];
                ss->contHist = &th->contHist[ss->movedPiece][move_to(m)][0];

                pos_do_move(pos, m);
                int v = -qsearch(th, ss + 1, -probcutBeta, -probcutBeta + 1, 0);
                if (v >= probcutBeta)
                    v = -search_node(th, ss + 1, -probcutBeta, -probcutBeta + 1,
                                     depth - ProbcutReduction, !cutNode, 0);
                pos_undo_move(pos, m);

                if (g_stop) return VALUE_DRAW;
                if (v >= probcutBeta) {
                    tt_store(tte, key, score_to_tt(v, ply), rawEval, BOUND_LOWER,
                             depth - 3, m, ttPv);
                    return v;
                }
            }
        }
    }

    /* internal iterative reduction */
    if (pvNode && depth >= IirPvDepth && ttMove == MOVE_NONE) depth -= 2;
    if (cutNode && depth >= IirCutDepth && ttMove == MOVE_NONE) depth -= 1;
    if (depth <= 0) return qsearch(th, ss, alpha, beta, 0);

moves_loop:;
    /*
     * The small ProbCut.  The table already holds a lower bound, from a
     * search nearly as deep as this one, that clears beta by a wide margin:
     * that is what ProbCut would have gone looking for, found without making
     * a move.  Also reached in check, which the full ProbCut skips.
     */
    if (SmallProbcut && !pvNode && !excluded && found
        && (ttBound & BOUND_LOWER) && ttDepth >= depth - 4
        && ttScore != VALUE_NONE && ttScore >= beta + SmallProbcut
        && ttScore < VALUE_TB_WIN && ttScore > -VALUE_TB_WIN
        && beta < VALUE_TB_WIN && beta > -VALUE_TB_WIN)
        return beta + SmallProbcut;

    MovePicker mp;
    mp_init(&mp, pos, th, ss, ttMove, MP_MAIN, 0, 0);

    Move quiets[64], caps[32];
    int quietCount = 0, capCount = 0;
    U64 checkSq[PIECE_TYPE_NB];
    int checkSqReady = 0;
    int bestScore = -VALUE_INFINITE;
    Move bestMove = MOVE_NONE;
    int moveCount = 0;
    Move m;

    while ((m = mp_next(&mp)) != MOVE_NONE) {
        if (m == excluded) continue;
#ifdef CE_DEBUG
        if (!pos_legal(pos, m)) abort();
#endif

        if (rootNode) {
            int isRoot = 0;
            for (int i = th->pvIdx; i < th->rootMoveCount; i++)
                if (th->rootMoves[i].move == m) { isRoot = 1; break; }
            if (!isRoot) continue;
        }

        moveCount++;
        ss->moveCount = moveCount;

        int capture = pos_is_capture(pos, m);
        if (!checkSqReady) { pos_check_squares(pos, checkSq); checkSqReady = 1; }
        int givesCheck = pos_gives_check_cs(pos, m, checkSq);
        int movedPiece = pos->board[move_from(m)];
        /* Read off the board while the board still describes the position
         * before the move: once pos_do_move has run, board[to] holds the
         * piece that arrived, not the one it took. */
        int capturedPt = capture ? captured_type(pos, m) : PAWN;
        int newDepth = depth - 1;
        int extension = 0;

        int hist = 0;
        if (!capture) {
            /* also leaves this node's attack map valid for the child, which
             * reads it through ss - 1 when it credits this move */
            need_threats(pos, ss);
            hist = MAIN_HIST(th, ss, us, m)
                 + (ss - 1)->contHist[movedPiece * 64 + move_to(m)]
                 + (ss - 2)->contHist[movedPiece * 64 + move_to(m)];
            if (PawnHistWeight)
                hist += th->pawnHist[pos->pawnKey & PAWN_HIST_MASK]
                                    [movedPiece][move_to(m)]
                        * PawnHistWeight / 128;
        }

        /* ---- shallow pruning ---- */
        if (!rootNode && bestScore > VALUE_MATED_IN_MAX_PLY
            && pos_non_pawn_pieces(pos, us) > 0) {

            int pd = depth < 63 ? depth : 63;
            int pm = moveCount < 63 ? moveCount : 63;
            int r = (capture ? LmrNoisy1024[pd][pm] + LmrNoisyBase
                             : LmrQuiet1024[pd][pm] + LmrQuietBase) / 1024;
            int hd = hist * 1024 / LmrHistDiv;
            if (hd > LmrHistMax) hd = LmrHistMax;
            if (hd < -LmrHistMax) hd = -LmrHistMax;
            int lmrDepth = newDepth - r + hd / 1024;
            if (lmrDepth < 0) lmrDepth = 0;

            if (!capture && !givesCheck) {
                /* late move pruning */
                if (moveCount >= (LmpBase + depth * depth) / (2 - improving))
                    mp.skipQuiets = 1;

                /* history pruning */
                if (lmrDepth < HistPruneDepth && hist < -HistPruneMult * depth)
                    continue;

                /* futility pruning */
                if (!ss->inCheck && lmrDepth < FutilityMaxDepth
                    && ss->staticEval + FutilityBase + FutilityMult * lmrDepth <= alpha)
                    continue;

                /* SEE pruning of quiets */
                if (!pos_see_ge(pos, m, -SeePruneQuiet * lmrDepth * lmrDepth))
                    continue;
            } else {
                /* Futility pruning of captures.  The quiet version has been
                 * here for a while; this is the same bet with the captured
                 * piece added to what the move could possibly be worth.  A
                 * check is exempt because it forces a reply, and a promotion
                 * because the piece it makes is not in SeeValue[captured]. */
                if (FutilityCaptBase && !givesCheck && !ss->inCheck
                    && move_type(m) != MT_PROMO
                    && lmrDepth < FutilityCaptDepth
                    && ss->staticEval + FutilityCaptBase
                       + FutilityCaptMult * lmrDepth
                       + SeeValue[capturedPt] <= alpha)
                    continue;

                /* SEE pruning of captures */
                if (!pos_see_ge(pos, m, -SeePruneNoisy * depth))
                    continue;
            }
        }

        /* ---- singular extension ---- */
        if (!rootNode && depth >= SingularMinDepth && m == ttMove && !excluded
            && ttScore != VALUE_NONE && (ttBound & BOUND_LOWER)
            && ttDepth >= depth - 3
            && ttScore > VALUE_MATED_IN_MAX_PLY && ttScore < VALUE_TB_WIN) {

            int singularBeta = ttScore
                             - (SingularMargin + SingularPvMargin * (ttPv && !pvNode))
                               * depth / 64;
            int singularDepth = (depth - 1) / 2;

            ss->excluded = m;
            int v = search_node(th, ss, singularBeta - 1, singularBeta,
                                singularDepth, cutNode, 0);
            ss->excluded = MOVE_NONE;
            /* The excluded search ran in this same frame and left its own
             * move count and table hit behind; the child reads both. */
            ss->moveCount = moveCount;
            ss->ttHit = found;

            if (g_stop) return VALUE_DRAW;

            if (v < singularBeta) {
                extension = 1;
                if (!pvNode && v < singularBeta - SingularDouble && ss->doubleExt <= 8) {
                    extension = 2;
                    /* The move is not merely the only one, it is the only one
                     * by a wide margin and nothing else comes close: in a
                     * non-PV, non-capture line that is nearly always a forced
                     * sequence, so spend a third ply on it. */
                    if (!ttCapture && v < singularBeta - SingularTriple
                        && ss->doubleExt <= 5)
                        extension = 3;
                    (ss + 1)->doubleExt = ss->doubleExt + 1;
                }
            } else if (v >= beta && v > VALUE_MATED_IN_MAX_PLY && v < VALUE_TB_WIN) {
                return v;            /* multi-cut */
            } else if (ttScore >= beta) {
                extension = -2;
            } else if (cutNode) {
                extension = -1;
            }
        } else if (givesCheck && depth > CheckExtDepth) {
            extension = 1;
        }

        newDepth += extension;
        if (newDepth < 0) newDepth = 0;   /* 0 drops into quiescence */

        ss->move = m;
        ss->movedPiece = movedPiece;
        ss->contHist = &th->contHist[movedPiece][move_to(m)][0];
        if ((ss + 1)->doubleExt < ss->doubleExt) (ss + 1)->doubleExt = ss->doubleExt;

        pos_do_move(pos, m);
        if (!TtPrefetchEarly) tt_prefetch(pos->key);
        if (CorrPrefetch) { corr_prefetch(th, pos); eval_prefetch(pos); }

        int64_t nodesBefore = rootNode ? th->nodes : 0;
        int score;
        int dIdx = depth < 63 ? depth : 63;
        int mIdx = moveCount < 63 ? moveCount : 63;

        if (depth >= 2 && moveCount > 1 + 2 * rootNode
            && (!capture || cutNode || !ttPv)) {

            /* Reduction in 1/1024 ply.  The window term replaces the old flat
             * "pvNode r--": a node searched with a window as wide as the root
             * window is on the principal variation in all but name, while one
             * searched with a null window is speculative and can be cut
             * harder.  Interpolating between the two is worth more than the
             * step function was. */
            int r1024 = capture ? LmrNoisy1024[dIdx][mIdx] + LmrNoisyBase
                                : LmrQuiet1024[dIdx][mIdx] + LmrQuietBase;
            {
                /* The root window has to be clamped before it is used as the
                 * yardstick: a mate score opens it to infinity, and an
                 * unclamped ratio then rounds to nothing at every node, which
                 * silently takes the reduction relief away from the whole
                 * principal variation exactly when it matters most. */
                int rd = th->rootDelta;
                if (rd < 16) rd = 16;
                if (rd > LmrDeltaCap) rd = LmrDeltaCap;
                int w = beta - alpha;
                if (w > rd) w = rd;
                r1024 -= w * LmrDeltaWeight / rd;
            }

            if (!capture) {
                /* History told the search where to look; let it also say how
                 * hard to look, but only within a couple of plies.  Before the
                 * cap this term alone could move the reduction by seven plies,
                 * which made the tree depend more on what had been searched
                 * before than on the position. */
                int h = hist * 1024 / LmrHistDiv;
                if (h > LmrHistMax) h = LmrHistMax;
                if (h < -LmrHistMax) h = -LmrHistMax;
                r1024 -= h;
            } else if (LmrCaptHistDiv) {
                /* Captures were reduced by position in the move list alone,
                 * with no account of how the same capture has fared
                 * elsewhere in this search.  `capturedPt` was taken before
                 * the move was made; reading it here would name the piece
                 * that arrived on the square instead of the one it took, and
                 * index a bucket belonging to some other capture entirely. */
                int h = th->captHist[movedPiece][move_to(m)][capturedPt]
                      * 1024 / LmrCaptHistDiv;
                if (h > LmrHistMax) h = LmrHistMax;
                if (h < -LmrHistMax) h = -LmrHistMax;
                r1024 -= h;
            }

            int r = r1024 / 1024;
            if (!improving) r++;
            if (cutNode) r += 2;
            if (ttPv) r--;
            /* `pos` is the position *after* the move here, so the second of
             * these used to be spelled `pos->checkers` -- the same condition
             * as givesCheck, applied twice, for two plies of relief where the
             * code read as one.  Both are now named and tunable: the default
             * reproduces the old behaviour exactly. */
            r -= LmrGivesCheck * (givesCheck != 0);
            r -= LmrInCheck * (ss->inCheck != 0);
            if (ttCapture && !capture) r++;
            if (mp.stage == ST_BAD_NOISY) r++;
            /* a node whose children keep failing high is not worth a full look */
            if ((ss + 1)->cutoffCnt > LmrCutoffCnt) r++;

            if (r < 0) r = 0;
            int d = newDepth - r;
            if (d < 1) d = 1;
            if (d > newDepth) d = newDepth;

            ss->reduction = newDepth - d;
            score = -search_node(th, ss + 1, -(alpha + 1), -alpha, d, 1, 0);
            ss->reduction = 0;

            if (score > alpha && d < newDepth) {
                int deeper = newDepth
                           + (score > bestScore + LmrDeeperMargin && newDepth < depth);
                /* ...and one shallower when the reduced search only just got
                 * over the line: barely better than what this node already
                 * has is not a reason to pay the full depth for it. */
                if (LmrShallower && score < bestScore + newDepth && deeper > d + 1)
                    deeper--;
                score = -search_node(th, ss + 1, -(alpha + 1), -alpha, deeper,
                                     !cutNode, 0);
                if (!capture) {
                    int bonus = score > alpha ? stat_bonus(newDepth)
                                              : -stat_bonus(newDepth);
                    update_cont_hist(ss, movedPiece, move_to(m), bonus);
                }
            }
        } else if (!pvNode || moveCount > 1) {
            score = -search_node(th, ss + 1, -(alpha + 1), -alpha, newDepth,
                                 !cutNode, 0);
        } else {
            score = alpha + 1;    /* force the PV search below */
        }

        if (pvNode && (moveCount == 1 || score > alpha)) {
            (ss + 1)->pvLine[0] = MOVE_NONE;
            score = -search_node(th, ss + 1, -beta, -alpha, newDepth, 0, 0);
        }

        pos_undo_move(pos, m);

        if (g_stop) return VALUE_DRAW;

        if (rootNode) {
            RootMove *rm = NULL;
            for (int i = 0; i < th->rootMoveCount; i++)
                if (th->rootMoves[i].move == m) { rm = &th->rootMoves[i]; break; }
            if (rm) {
                rm->effort += th->nodes - nodesBefore;
                if (moveCount == 1 || score > alpha) {
                    rm->score = score;
                    rm->seldepth = th->selDepth;
                    rm->pv[0] = m;
                    int n = 1;
                    for (const Move *q = (ss + 1)->pvLine;
                         *q != MOVE_NONE && n < MAX_PLY; q++)
                        rm->pv[n++] = *q;
                    rm->pvLen = n;
                } else {
                    rm->score = -VALUE_INFINITE;
                }
            }

            /*
             * The soft limit, inside the iteration.
             *
             * Between iterations the search compares against
             * OptimumTime * factor; inside one, only MaximumTime applies, and
             * that is three to five times OptimumTime.  So an iteration that
             * turns out to be long overshoots the soft target by up to that
             * much, and on a bullet clock that is the difference between
             * banking the time and not having it for the next move.
             *
             * Checked here rather than in check_time because a root move
             * boundary is the one place where stopping is cheap: the move just
             * searched has its score recorded above, so the iteration has a
             * fresh opinion about the move that would actually be played.
             * Never at depth 1, which has to finish.
             */
            if (TmSoftInIter && th->id == 0 && th->rootDepth > 1
                && Limits.depth == 0 && Limits.nodes == 0 && !Limits.infinite
                && OptimumTime > 0
                && (double)elapsed() > (double)OptimumTime * TimeFactor
                                       * (double)TmSoftInIter / 100.0)
                g_stop = 1;
        }

        if (score > bestScore) {
            bestScore = score;
            if (score > alpha) {
                bestMove = m;
                if (pvNode && !rootNode) update_pv(ss->pvLine, m, (ss + 1)->pvLine);
                if (score >= beta) {
                    ss->cutoffCnt += 1 + (ttMove == MOVE_NONE);
                    break;
                }
                alpha = score;
            }
        }

        if (m != bestMove) {
            if (capture && capCount < 32) caps[capCount++] = m;
            else if (!capture && quietCount < 64) quiets[quietCount++] = m;
        }
    }

    if (moveCount == 0)
        return excluded ? alpha : (ss->inCheck ? -VALUE_MATE + ply : VALUE_DRAW);

    /* A fail-high is a lower bound, and the further it overshoots beta the
     * less of the overshoot is real -- one lucky line can carry it.  Pull it
     * towards beta, less so the deeper the search behind it. */
    if (FailHighAvg && bestScore >= beta
        && bestScore < VALUE_TB_WIN && bestScore > -VALUE_TB_WIN
        && alpha < VALUE_TB_WIN && alpha > -VALUE_TB_WIN
        && beta < VALUE_TB_WIN && beta > -VALUE_TB_WIN)
        bestScore = (bestScore * depth + beta) / (depth + 1);

    if (bestMove != MOVE_NONE) {
        if (!pos_is_capture(pos, bestMove))
            update_quiet_stats(th, ss, pos, bestMove,
                               depth + (bestScore > beta + QuietBonusMargin),
                               quiets, quietCount);
        update_capture_stats(th, pos, bestMove, depth, caps, capCount);
        /* The opponent's quiet move came first in their list -- first after
         * the table's move, if they had one -- and it has just been
         * refuted.  Their ordering put it there; tell it so. */
        if (EarlyRefute && (ss - 1)->move != MOVE_NONE && (ss - 1)->move != MOVE_NULL
            && (ss - 1)->movedPiece != NO_PIECE
            && (ss - 1)->moveCount == 1 + (ss - 1)->ttHit
            && pos_state(pos)->captured == NO_PIECE
            && move_type((ss - 1)->move) != MT_PROMO)
            update_cont_hist(ss - 1, (ss - 1)->movedPiece, move_to((ss - 1)->move),
                             -stat_bonus(depth));
    } else if ((ss - 1)->move != MOVE_NONE && (ss - 1)->move != MOVE_NULL
               && (ss - 1)->movedPiece != NO_PIECE) {
        Move prev = (ss - 1)->move;
        if (PriorFailLow == 0) {
            /* The old update, kept so the fix below can be measured against
             * it.  It said it rewarded the previous move and penalised it,
             * and it passed `ss` where the previous move's frame is `ss - 1`,
             * so every weight landed one continuation ply out of place. */
            if (!pos->checkers)
                update_cont_hist(ss, (ss - 1)->movedPiece, move_to(prev),
                                 -stat_bonus(depth));
        } else if (PriorFailLow == 3) {
            /* no update at all */
        } else if (PriorFailLow == 4) {
            /* The old penalty, aimed at the frame the move was chosen in. */
            if (!pos->checkers && pos_state(pos)->captured == NO_PIECE
                && move_type(prev) != MT_PROMO)
                update_cont_hist(ss - 1, (ss - 1)->movedPiece, move_to(prev),
                                 -stat_bonus(depth) * 3 / 4);
        } else if (pos_state(pos)->captured == NO_PIECE
                   && move_type(prev) != MT_PROMO) {
            /*
             * Nothing here raised alpha, so the opponent's quiet move that led
             * here refuted everything we had: from their side of the board it
             * failed high.  Credit it in their continuation histories -- the
             * frame is ss - 1, the node where that move was chosen -- and,
             * from PriorFailLow = 2, in their butterfly table, scaled by how
             * convincing the refutation was.
             */
            int bonus = stat_bonus(depth);
            if (PriorFailLow >= 2) {
                int mult = (depth > 6) + (pvNode || cutNode)
                         + ((ss - 1)->moveCount > 11);
                bonus = bonus * (mult + 1) / 2;
                hist_bump(&MAIN_HIST(th, ss - 1, !us, prev),
                          bonus / 2, HIST_MAX);
            }
            update_cont_hist(ss - 1, (ss - 1)->movedPiece, move_to(prev), bonus);
        }
    }

    if (!excluded) {
        int bound = bestScore >= beta ? BOUND_LOWER
                  : (pvNode && bestMove != MOVE_NONE) ? BOUND_EXACT : BOUND_UPPER;
        tt_store(tte, key, score_to_tt(bestScore, ply), rawEval, bound, depth,
                 bestMove, ttPv);

        /* correction history: how far off was the static eval? */
        if (!ss->inCheck && rawEval != VALUE_NONE
            && !(bestScore >= beta && bestScore <= ss->staticEval)
            && !(bestMove == MOVE_NONE && bestScore >= ss->staticEval))
            corr_update(th, pos, depth, bestScore - ss->staticEval);
    }

    return bestScore;
}

/* ------------------------------------------------------------------ */
/* iterative deepening                                                 */
/* ------------------------------------------------------------------ */

/* Everything that failed low this iteration carries score == -VALUE_INFINITE,
 * so sorting on the score alone left the whole tail in whatever order the
 * generator happened to produce.  Falling back on the previous iteration's
 * score keeps the ordering the search had already earned. */
static int root_move_less(const RootMove *a, const RootMove *b) {
    if (a->score != b->score) return a->score < b->score;
    return a->prevScore < b->prevScore;
}

static void sort_root_moves(Thread *th, int from) {
    for (int i = from + 1; i < th->rootMoveCount; i++) {
        RootMove tmp = th->rootMoves[i];
        int j = i;
        while (j > from && root_move_less(&th->rootMoves[j - 1], &tmp)) {
            th->rootMoves[j] = th->rootMoves[j - 1];
            j--;
        }
        th->rootMoves[j] = tmp;
    }
}

static void print_info(Thread *th, int depth, int multiPvIdx) {
    RootMove *rm = &th->rootMoves[multiPvIdx];
    int64_t nodes = 0;
    for (int i = 0; i < g_threadCount; i++) nodes += Threads[i]->nodes;
    int64_t ms = elapsed();
    if (ms < 1) ms = 1;

    char buf[4096];
    int n = 0;
    n += sprintf(buf + n, "info depth %d seldepth %d multipv %d score ",
                 depth, rm->seldepth, multiPvIdx + 1);
    if (rm->score >= VALUE_MATE_IN_MAX_PLY)
        n += sprintf(buf + n, "mate %d", (VALUE_MATE - rm->score + 1) / 2);
    else if (rm->score <= VALUE_MATED_IN_MAX_PLY)
        n += sprintf(buf + n, "mate %d", -(VALUE_MATE + rm->score) / 2);
    else
        n += sprintf(buf + n, "cp %d", rm->score);
    n += sprintf(buf + n, " nodes %lld nps %lld hashfull %d time %lld pv",
                 (long long)nodes, (long long)(nodes * 1000 / ms),
                 tt_hashfull(), (long long)ms);
    for (int i = 0; i < rm->pvLen && n < 3900; i++) {
        char mv[8];
        move_to_uci(rm->pv[i], mv);
        n += sprintf(buf + n, " %s", mv);
    }
    printf("%s\n", buf);
    fflush(stdout);
}

static void thread_search(Thread *th) {
    /* Offset by 7 so that (ss-6) is always inside the array. */
    SearchStack *ss = &th->stack[7];
    memset(th->stack, 0, sizeof(th->stack));
    for (int i = 0; i < MAX_PLY + 12; i++) {
        th->stack[i].contHist = &th->contHist[NO_PIECE][0][0];
        th->stack[i].staticEval = VALUE_NONE;
        th->stack[i].move = MOVE_NONE;
        th->stack[i].movedPiece = NO_PIECE;
        th->stack[i].excluded = MOVE_NONE;
    }

    th->selDepth = 0;
    th->nmpMinPly = 0;
    th->completedDepth = 0;

    int multiPV = g_multiPV;
    if (multiPV > th->rootMoveCount) multiPV = th->rootMoveCount;

    int lastBestScore = -VALUE_INFINITE;
    Move lastBestMove = MOVE_NONE;
    int stability = 0;
    int mateStable = 0;

    int maxDepth = Limits.depth > 0 ? Limits.depth : MAX_PLY - 8;

    /* Every thread searches every depth.  The old scheme had the helpers skip
     * depths on a fixed pattern, which is how Lazy SMP was first done but
     * spends most of a helper thread on iterations the main thread has already
     * finished; sharing one transposition table is enough to make the threads
     * diverge, and each of them then contributes a full-depth opinion to the
     * vote at the end. */
    for (int depth = 1; depth <= maxDepth && !g_stop; depth++) {
        th->rootDepth = depth;
        for (int i = 0; i < th->rootMoveCount; i++)
            th->rootMoves[i].prevScore = th->rootMoves[i].score;

        for (th->pvIdx = 0; th->pvIdx < multiPV && !g_stop; th->pvIdx++) {
            th->selDepth = 0;

            int prev = th->rootMoves[th->pvIdx].avgScore;
            int delta = AspInitDelta + (prev > -VALUE_INFINITE
                                        ? prev * prev / AspScoreDiv : 0);
            /* Lazy SMP: every thread searching every depth with the same
             * window leaves the shared table as the only thing making them
             * diverge.  Widening the helpers' windows by different amounts
             * gives them different re-search patterns and so different trees,
             * at no cost to the main thread, which keeps its own window. */
            if (SmpJitter && th->id)
                delta += delta * ((th->id * 7) % (SmpJitter + 1)) / 16;
            int alpha = -VALUE_INFINITE, beta = VALUE_INFINITE;
            if (depth >= 4 && prev > -VALUE_INFINITE && prev < VALUE_INFINITE) {
                alpha = prev - delta < -VALUE_INFINITE ? -VALUE_INFINITE : prev - delta;
                beta  = prev + delta > VALUE_INFINITE ? VALUE_INFINITE : prev + delta;
            }
            th->rootDelta = beta - alpha;

            int failedHigh = 0;
            while (1) {
                int adjDepth = depth - failedHigh;
                if (adjDepth < 1) adjDepth = 1;
                int score = search_node(th, ss, alpha, beta, adjDepth, 0, 1);

                sort_root_moves(th, th->pvIdx);
                if (g_stop) break;

                if (score <= alpha) {
                    beta = (alpha + beta) / 2;
                    alpha = score - delta < -VALUE_INFINITE ? -VALUE_INFINITE : score - delta;
                    failedHigh = 0;
                } else if (score >= beta) {
                    beta = score + delta > VALUE_INFINITE ? VALUE_INFINITE : score + delta;
                    failedHigh++;
                    if (failedHigh > 3) failedHigh = 3;
                } else {
                    break;
                }
                delta += delta / 3 + 2;
                if (alpha >= beta) { alpha = -VALUE_INFINITE; beta = VALUE_INFINITE; }
            }

            RootMove *cur = &th->rootMoves[th->pvIdx];
            if (cur->score > -VALUE_INFINITE && cur->score < VALUE_INFINITE)
                cur->avgScore = cur->avgScore == -VALUE_INFINITE
                              ? cur->score : (2 * cur->score + cur->avgScore) / 3;

            if (th->id == 0 && g_showInfo && (!g_stop || th->pvIdx == 0))
                print_info(th, depth, th->pvIdx);
        }

        if (!g_stop) th->completedDepth = depth;
#ifdef CE_TIME_DEBUG
        if (th->id == 0) DbgLastIterEnd = elapsed();
#endif

        if (th->id != 0) continue;

        /* ---- time management on the main thread ---- */
        if (th->rootMoves[0].move == lastBestMove) stability++;
        else { stability = 0; lastBestMove = th->rootMoves[0].move; }

        int score = th->rootMoves[0].score;
        if (Limits.depth == 0 && Limits.nodes == 0 && !Limits.infinite
            && OptimumTime > 0) {

            double factor = 1.0;
            factor *= (double)TmStabBase / 100.0
                    - (double)TmStabStep / 100.0
                      * (stability < TmStabMax ? stability : TmStabMax);
            if (lastBestScore > -VALUE_INFINITE) {
                int diff = lastBestScore - score;
                if (diff > TmDropMargin1) factor *= (double)TmDropMult1 / 100.0;
                if (diff > TmDropMargin2) factor *= (double)TmDropMult2 / 100.0;
                if (diff < -TmRiseMargin) factor *= (double)TmRiseMult / 100.0;
            }
            if (th->rootMoveCount == 1) factor *= (double)TmSingleMove / 100.0;

            /* If nearly the whole tree went into the move we are about to
             * play, there is little left to find out; if it went elsewhere,
             * the root is still unsettled and deserves longer. */
            if (th->nodes > 0) {
                double effort = (double)th->rootMoves[0].effort / (double)th->nodes;
                factor *= (double)TimeNodeEffort / 100.0
                        - (double)TmEffortMult / 100.0 * effort;
                double floor = (double)TmFactorMin / 100.0;
                if (factor < floor) factor = floor;
            }

            TimeFactor = factor;
            if ((double)elapsed() > (double)OptimumTime * factor) g_stop = 1;

            /* A mate the finished iteration actually resolved is enough: it
             * lies inside the horizon, so searching on would only confirm it.
             * The bound has to be the depth itself -- allowing 2*(depth-2)
             * stopped on mates far beyond the horizon, and the engine then
             * announced (and played) a mate in 14 in a position where a mate
             * in 7 was there to be found two plies deeper.
             *
             * Finding a mate inside the horizon is not the same as finding the
             * shortest one, though: reductions can hide a quicker mate behind
             * a longer one.  Requiring the distance to survive one more
             * iteration costs a few milliseconds and stops the engine
             * announcing a mate in three with a mate in two on the board. */
            if (score >= VALUE_MATE_IN_MAX_PLY) {
                if (score == lastBestScore) mateStable++;
                else mateStable = 0;
                if (VALUE_MATE - score <= depth && mateStable >= 2) g_stop = 1;
            } else {
                mateStable = 0;
            }
        }
        lastBestScore = score;
    }
}

/* ------------------------------------------------------------------ */
/* threads                                                             */
/* ------------------------------------------------------------------ */

/*
 * The helper threads are a pool, woken for each search rather than created
 * for it.
 *
 * They used to be created and joined on every move.  What that costs is not
 * the thread object, it is the thread-local storage each one carries: the
 * pawn hash is 1 MB and the network's accumulator stack another 0.6, and
 * Windows commits and zeroes all of it the first time the thread touches it.
 * A six-thread search therefore paid for about eight megabytes of zeroing
 * before it could start, on every move, and threw away a warm pawn hash each
 * time it finished.
 *
 * Keeping the threads alive is safe without any further bookkeeping because
 * both of those tables are already self-validating: every accumulator entry
 * carries the zobrist key of the position it belongs to and is rebuilt if it
 * does not match, and a pawn hash entry is by construction a function of the
 * pawn placement alone.  Neither can carry anything stale into a new search;
 * the worst a leftover entry can do is be ignored.
 */
static int PoolSearching[MAX_THREADS];
static int PoolExit = 0;
static int PoolLive = 0;              /* helper threads that exist */

#ifdef _WIN32
static CRITICAL_SECTION PoolLock;
static CONDITION_VARIABLE PoolGo, PoolDone;
static HANDLE PoolHandles[MAX_THREADS];
#define POOL_LOCK()     EnterCriticalSection(&PoolLock)
#define POOL_UNLOCK()   LeaveCriticalSection(&PoolLock)
#define POOL_WAIT(cv)   SleepConditionVariableCS(&(cv), &PoolLock, INFINITE)
#define POOL_WAKE(cv)   WakeAllConditionVariable(&(cv))
#else
static pthread_mutex_t PoolLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t PoolGo = PTHREAD_COND_INITIALIZER;
static pthread_cond_t PoolDone = PTHREAD_COND_INITIALIZER;
static pthread_t PoolHandles[MAX_THREADS];
#define POOL_LOCK()     pthread_mutex_lock(&PoolLock)
#define POOL_UNLOCK()   pthread_mutex_unlock(&PoolLock)
#define POOL_WAIT(cv)   pthread_cond_wait(&(cv), &PoolLock)
#define POOL_WAKE(cv)   pthread_cond_broadcast(&(cv))
#endif

static void pool_worker(int id) {
    POOL_LOCK();
    for (;;) {
        while (!PoolSearching[id] && !PoolExit) POOL_WAIT(PoolGo);
        if (PoolExit) break;
        POOL_UNLOCK();

        thread_search(Threads[id]);

        POOL_LOCK();
        PoolSearching[id] = 0;
        POOL_WAKE(PoolDone);
    }
    POOL_UNLOCK();
}

#ifdef _WIN32
static DWORD WINAPI thread_entry(LPVOID arg) {
    pool_worker((int)(intptr_t)arg);
    return 0;
}
#else
static void *thread_entry(void *arg) {
    pool_worker((int)(intptr_t)arg);
    return NULL;
}
#endif

/* Bring the pool up to `n` helpers (ids 1 .. n-1; id 0 is the caller). */
static void pool_ensure(int n) {
#ifdef _WIN32
    static int lockReady = 0;
    if (!lockReady) {
        InitializeCriticalSection(&PoolLock);
        InitializeConditionVariable(&PoolGo);
        InitializeConditionVariable(&PoolDone);
        lockReady = 1;
    }
#endif
    for (int i = PoolLive + 1; i < n; i++) {
        PoolSearching[i] = 0;
#ifdef _WIN32
        PoolHandles[i] = CreateThread(NULL, 0, thread_entry,
                                      (LPVOID)(intptr_t)i, 0, NULL);
        if (!PoolHandles[i]) break;
#else
        if (pthread_create(&PoolHandles[i], NULL, thread_entry,
                           (void *)(intptr_t)i))
            break;
#endif
        PoolLive = i;
    }
}

/* Hand the pool a search and wait for every helper to finish it. */
static void pool_run(int n) {
    if (n <= 1) return;
    POOL_LOCK();
    for (int i = 1; i < n && i <= PoolLive; i++) PoolSearching[i] = 1;
    POOL_WAKE(PoolGo);
    POOL_UNLOCK();
}

static void pool_join(int n) {
    if (n <= 1) return;
    POOL_LOCK();
    for (;;) {
        int busy = 0;
        for (int i = 1; i < n && i <= PoolLive; i++) busy |= PoolSearching[i];
        if (!busy) break;
        POOL_WAIT(PoolDone);
    }
    POOL_UNLOCK();
}

void search_setup_threads(int n) {
    if (n < 1) n = 1;
    if (n > MAX_THREADS) n = MAX_THREADS;
    for (int i = ThreadsAllocated; i < n; i++) {
        Threads[i] = (Thread *)calloc(1, sizeof(Thread));
        if (!Threads[i]) { n = i; break; }
        Threads[i]->id = i;
    }
    if (n > ThreadsAllocated) ThreadsAllocated = n;
    g_threadCount = n;
}

void search_new_game(void) {
    tt_clear();
    for (int i = 0; i < ThreadsAllocated; i++) {
        if (!Threads[i]) continue;
        memset(Threads[i]->mainHist, 0, sizeof(Threads[i]->mainHist));
        memset(Threads[i]->captHist, 0, sizeof(Threads[i]->captHist));
        memset(Threads[i]->contHist, 0, sizeof(Threads[i]->contHist));
        memset(Threads[i]->counterMove, 0, sizeof(Threads[i]->counterMove));
        memset(Threads[i]->pawnHist, 0, sizeof(Threads[i]->pawnHist));
        memset(Threads[i]->pawnCorrHist, 0, sizeof(Threads[i]->pawnCorrHist));
        memset(Threads[i]->minorCorrHist, 0, sizeof(Threads[i]->minorCorrHist));
        memset(Threads[i]->majorCorrHist, 0, sizeof(Threads[i]->majorCorrHist));
        memset(Threads[i]->nonPawnCorrHist, 0, sizeof(Threads[i]->nonPawnCorrHist));
    }
}

void search_go(const Position *rootPos, const SearchLimits *lim, SearchResult *res) {
    search_init();
    if (ThreadsAllocated == 0) search_setup_threads(g_threadCount);

    Limits = *lim;
    g_stop = 0;
    RootPly = rootPos->histCount;
    RootSide = rootPos->side;
    init_time(lim, rootPos->side, RootPly);
    /* From here on the limits and the clock are this search's own, so a
     * ponder hit arriving from another thread will replace them rather than
     * be replaced by them.  Nothing may re-time the search before this. */
    g_searchStarted = 1;
    tt_new_search();

    memset(res, 0, sizeof(*res));
    strcpy(res->bestmove, "0000");

    Move rootList[MAX_MOVES];
    int nRoot = gen_legal(rootPos, rootList);
    if (nRoot == 0) {
        res->score = rootPos->checkers ? -VALUE_MATE : 0;
        res->mate = rootPos->checkers ? 0 : 0;
        return;
    }

    for (int i = 0; i < g_threadCount; i++) {
        Thread *th = Threads[i];
        th->pos = *rootPos;
        th->pos.rootHist = th->pos.histCount;
        th->nodes = 0;
        th->rootMoveCount = nRoot;
        th->pvIdx = 0;
        for (int j = 0; j < nRoot; j++) {
            th->rootMoves[j].move = rootList[j];
            th->rootMoves[j].score = -VALUE_INFINITE;
            th->rootMoves[j].prevScore = -VALUE_INFINITE;
            th->rootMoves[j].avgScore = -VALUE_INFINITE;
            th->rootMoves[j].effort = 0;
            th->rootMoves[j].seldepth = 0;
            th->rootMoves[j].pv[0] = rootList[j];
            th->rootMoves[j].pvLen = 1;
        }
    }

    pool_ensure(g_threadCount);
    pool_run(g_threadCount);

#ifdef CE_TIME_DEBUG
    DbgChecks = DbgStopSetAt = DbgLastIterEnd = 0;
#endif
    thread_search(Threads[0]);
#ifdef CE_TIME_DEBUG
    if (MaximumTime > 0 && elapsed() > MaximumTime + 100)
        fprintf(stderr, "[ce] overshoot: elapsed=%lld opt=%lld max=%lld "
                        "checks=%lld stopSetAt=%lld lastIterEnd=%lld nodes=%lld\n",
                (long long)elapsed(), (long long)OptimumTime, (long long)MaximumTime,
                (long long)DbgChecks, (long long)DbgStopSetAt,
                (long long)DbgLastIterEnd, (long long)Threads[0]->nodes);
#endif
    g_stop = 1;
    pool_join(g_threadCount);

    /*
     * Pick the move the threads agree on rather than the one found by
     * whichever thread happened to finish deepest.  Each thread votes with a
     * weight that grows with both its depth and how far its score is above
     * the worst score any thread returned, so a deep thread and a confident
     * thread both count, and a single outlier cannot decide the move.
     */
    Thread *best = Threads[0];
    if (g_threadCount > 1) {
        int minScore = VALUE_INFINITE;
        for (int i = 0; i < g_threadCount; i++) {
            int sc = Threads[i]->rootMoves[0].score;
            if (Threads[i]->completedDepth > 0 && sc > -VALUE_INFINITE && sc < minScore)
                minScore = sc;
        }
        if (minScore == VALUE_INFINITE) minScore = 0;

        int64_t votes[MAX_MOVES];
        Move voted[MAX_MOVES];
        int nVoted = 0;
        for (int i = 0; i < g_threadCount; i++) {
            Thread *th = Threads[i];
            if (th->completedDepth == 0 || th->rootMoves[0].score == -VALUE_INFINITE)
                continue;
            Move m = th->rootMoves[0].move;
            int64_t w = (int64_t)(th->rootMoves[0].score - minScore + 14)
                      * (int64_t)th->completedDepth;
            int k = 0;
            while (k < nVoted && voted[k] != m) k++;
            if (k == nVoted) { voted[nVoted] = m; votes[nVoted] = 0; nVoted++; }
            votes[k] += w;
        }

        for (int i = 0; i < g_threadCount; i++) {
            Thread *th = Threads[i];
            if (th->completedDepth == 0 || th->rootMoves[0].score == -VALUE_INFINITE)
                continue;
            int bScore = best->rootMoves[0].score, tScore = th->rootMoves[0].score;
            if (bScore >= VALUE_MATE_IN_MAX_PLY) {
                /* announce the shortest mate anyone found */
                if (tScore > bScore) best = th;
            } else if (tScore >= VALUE_MATE_IN_MAX_PLY) {
                best = th;
            } else {
                int bk = 0, tk = 0;
                while (bk < nVoted && voted[bk] != best->rootMoves[0].move) bk++;
                while (tk < nVoted && voted[tk] != th->rootMoves[0].move) tk++;
                int64_t bv = bk < nVoted ? votes[bk] : -1;
                int64_t tv = tk < nVoted ? votes[tk] : -1;
                if (tv > bv || (tv == bv && th->completedDepth > best->completedDepth))
                    best = th;
            }
        }
    }

    RootMove *rm = &best->rootMoves[0];
    if (rm->score == -VALUE_INFINITE) rm->score = 0;   /* stopped before depth 1 */
    move_to_uci(rm->move, res->bestmove);
    res->ponder[0] = 0;
    if (rm->pvLen > 1) {
        move_to_uci(rm->pv[1], res->ponder);
    } else {
        /*
         * No second move in the principal variation, so nothing to ponder on
         * -- and that happens often enough to matter: an iteration cut short,
         * a window that failed high, or a child that claimed a draw all leave
         * a one-move PV, and it was costing roughly a third of the chances to
         * think on the opponent's clock.
         *
         * The table almost always knows anyway.  Play our move and ask it
         * what the reply was.
         */
        Position p = *rootPos;
        if (p.histCount < MAX_HIST - 2) {
            pos_do_move(&p, rm->move);
            int found;
            TTEntry *tte = tt_probe(p.key, &found);
            if (found && tte->move != MOVE_NONE
                && pos_pseudo_legal(&p, tte->move) && pos_legal(&p, tte->move))
                move_to_uci(tte->move, res->ponder);
        }
    }

    int64_t nodes = 0;
    for (int i = 0; i < g_threadCount; i++) nodes += Threads[i]->nodes;
    int64_t ms = elapsed();
    if (ms < 1) ms = 1;

    res->score = rm->score;
    if (rm->score >= VALUE_MATE_IN_MAX_PLY)
        res->mate = (VALUE_MATE - rm->score + 1) / 2;
    else if (rm->score <= VALUE_MATED_IN_MAX_PLY)
        res->mate = -(VALUE_MATE + rm->score) / 2;
    else
        res->mate = 0;
    res->depth = best->completedDepth;
    res->seldepth = rm->seldepth;
    res->nodes = nodes;
    res->timeMs = ms;
    res->nps = (int)(nodes * 1000 / ms);
    res->hashfull = tt_hashfull();
    res->optimumMs = OptimumTime;
    res->maximumMs = MaximumTime;

    int n = 0;
    res->pv[0] = 0;
    for (int i = 0; i < rm->pvLen && n < 1000; i++) {
        char mv[8];
        move_to_uci(rm->pv[i], mv);
        n += sprintf(res->pv + n, i ? " %s" : "%s", mv);
    }
}
