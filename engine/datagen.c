/*
 * datagen.c -- training positions from the engine's own games.
 *
 *     ce.exe datagen out=sp0.bin seed=1 nodes=5000 book=openings_big.epd
 *
 * The lichess evaluation dump the network was first trained on has deep
 * scores but no results, and its positions are the ones people asked lichess
 * to analyse.  This plays the engine against itself at a fixed node count and
 * records, for every quiet position on the way, the search's score *and the
 * result of the game*, so that the trainer can blend the two.
 *
 * One process plays one game at a time on one thread with its own hash table;
 * run one process per core.  Every game starts from a random line of the
 * opening book plus a few uniformly random plies, and is thrown away before
 * it starts if the engine already thinks one side is clearly better.
 *
 * The output is the trainer's 32-byte record, exactly as nnue/extract.c
 * writes it, with the result in the spare 16 bits:
 *
 *     pad = 0  no result (the lichess dump)
 *           1  Black won      2  draw      3  White won
 *
 * The score is put on the network's own scale (centipawns as the dump uses
 * them) by undoing NnueScale, so that a self-play label and a dump label mean
 * the same thing to the trainer.  Positions are skipped by the same rules the
 * dump extractor applies: side to move in check, or a best move that captures
 * or promotes.  Mate scores are skipped too.
 *
 * The run stops after `games` games, or when a file named `<out>.stop`
 * appears; a game is written only once it is finished, in one call.
 */
#include "ce.h"
#include <stdio.h>
#include <stdlib.h>

#pragma pack(push, 1)
typedef struct {
    uint64_t occ;
    uint8_t  pieces[16];
    int16_t  score;        /* network centipawns, White's point of view */
    uint8_t  stm;
    uint8_t  flags;
    uint8_t  wksq, bksq;
    uint16_t pad;          /* result, see above */
} DgRec;
#pragma pack(pop)

typedef char dg_rec_size_check[sizeof(DgRec) == 32 ? 1 : -1];

static uint64_t DgRng;
static uint64_t dg_rand(void) {
    DgRng ^= DgRng >> 12; DgRng ^= DgRng << 25; DgRng ^= DgRng >> 27;
    return DgRng * 2685821657736338717ULL;
}
static int dg_below(int n) { return (int)((dg_rand() >> 33) % (uint64_t)n); }

#define DG_MAX_BOOK  20000
#define DG_MAX_GAME  600

static char *Book[DG_MAX_BOOK];
static int BookSize;

static void load_book(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "datagen: cannot open book %s\n", path); return; }
    char line[512];
    while (BookSize < DG_MAX_BOOK && fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
        /* EPD: the first four fields are the position; the clocks are ours */
        char fen[256] = "";
        int field = 0;
        size_t n = 0;
        for (const char *p = line; *p && *p != '\n' && *p != '\r'; p++) {
            if (*p == ' ' && ++field == 4) break;
            if (n < sizeof fen - 8) fen[n++] = *p;
        }
        fen[n] = 0;
        if (field < 3) continue;
        strcat(fen, " 0 1");
        Book[BookSize] = (char *)malloc(strlen(fen) + 1);
        strcpy(Book[BookSize++], fen);
    }
    fclose(f);
}

static void make_rec(const Position *pos, int scoreWhite, DgRec *r) {
    memset(r, 0, sizeof *r);
    r->occ = pos->occ;
    int i = 0;
    for (U64 bb = pos->occ; bb; i++) {
        int sq = pop_lsb(&bb);
        int code = pos->board[sq];
        if (i & 1) r->pieces[i >> 1] |= (uint8_t)(code << 4);
        else       r->pieces[i >> 1]  = (uint8_t)code;
    }
    r->score = (int16_t)scoreWhite;
    r->stm = (uint8_t)pos->side;
    r->wksq = (uint8_t)lsb(pieces_cp(pos, WHITE, KING));
    r->bksq = (uint8_t)lsb(pieces_cp(pos, BLACK, KING));
}

static int search_pos(Position *pos, int64_t nodes, Move *best) {
    SearchLimits lim;
    memset(&lim, 0, sizeof lim);
    lim.nodes = nodes;
    SearchResult res;
    pos->rootHist = pos->histCount;
    search_go(pos, &lim, &res);
    *best = move_from_uci(pos, res.bestmove);
    if (res.mate) return res.score > 0 ? VALUE_MATE : -VALUE_MATE;
    return res.score;
}

/* A random opening: a book line plus `plies` uniformly random moves.  Returns
 * 0 if the line ran into a position with no moves. */
static int random_opening(Position *pos, int plies) {
    static const char *START =
        "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1";
    pos_set_fen(pos, BookSize ? Book[dg_below(BookSize)] : START);
    for (int i = 0; i < plies; i++) {
        Move list[MAX_MOVES];
        int n = gen_legal(pos, list);
        if (n == 0) return 0;
        pos_do_move(pos, list[dg_below(n)]);
    }
    Move list[MAX_MOVES];
    return gen_legal(pos, list) > 0;
}

int datagen_main(int argc, char **argv) {
    const char *out = "datagen.bin", *book = "";
    int64_t nodes = 5000, games = 1000000000LL;
    uint64_t seed = 1;
    int randMin = 2, randMax = 6, openMax = 400;
    int winScore = 1600, winPlies = 6, drawScore = 15, drawPlies = 12,
        drawFrom = 80, maxPlies = 400;

    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        const char *eq = strchr(a, '=');
        if (!eq) continue;
        const char *v = eq + 1;
        size_t k = (size_t)(eq - a);
#define ARG(name) (k == strlen(name) && !strncmp(a, name, k))
        if (ARG("out")) out = v;
        else if (ARG("book")) book = v;
        else if (ARG("nodes")) nodes = atoll(v);
        else if (ARG("games")) games = atoll(v);
        else if (ARG("seed")) seed = strtoull(v, NULL, 10);
        else if (ARG("randmin")) randMin = atoi(v);
        else if (ARG("randmax")) randMax = atoi(v);
        else if (ARG("openmax")) openMax = atoi(v);
        else if (ARG("win")) winScore = atoi(v);
        else if (ARG("winplies")) winPlies = atoi(v);
        else if (ARG("drawscore")) drawScore = atoi(v);
        else if (ARG("drawplies")) drawPlies = atoi(v);
        else if (ARG("drawfrom")) drawFrom = atoi(v);
        else if (ARG("maxplies")) maxPlies = atoi(v);
        else fprintf(stderr, "datagen: unknown argument %s\n", a);
#undef ARG
    }
    if (maxPlies > DG_MAX_GAME) maxPlies = DG_MAX_GAME;

    if (!nnue_available()) {
        fprintf(stderr, "datagen: no network loaded\n");
        return 1;
    }
    g_evalMode = EVAL_BLEND;
    g_showInfo = 0;
    DgRng = seed * 0x9E3779B97F4A7C15ULL + 0x1234567ULL;
    for (int i = 0; i < 8; i++) dg_rand();
    if (book[0]) load_book(book);

    char stopPath[1024];
    snprintf(stopPath, sizeof stopPath, "%s.stop", out);

    FILE *f = fopen(out, "ab");
    if (!f) { fprintf(stderr, "datagen: cannot open %s\n", out); return 1; }

    static Position pos;
    static DgRec recs[DG_MAX_GAME];
    int64_t played = 0, written = 0, wins[3] = { 0, 0, 0 }, rejected = 0;
    int64_t t0 = now_ms(), lastReport = t0;
    fprintf(stderr, "datagen: %s nodes=%lld seed=%llu book=%d lines\n", out,
            (long long)nodes, (unsigned long long)seed, BookSize);

    while (played < games) {
        FILE *stop = fopen(stopPath, "r");
        if (stop) { fclose(stop); break; }

        search_new_game();
        int plies = randMin + dg_below(randMax - randMin + 1);
        if (!random_opening(&pos, plies)) { rejected++; continue; }
        Move m;
        int s0 = search_pos(&pos, nodes, &m);
        if (s0 > openMax || s0 < -openMax) { rejected++; continue; }

        int nrec = 0, result = -1;    /* result: 0 Black won, 1 draw, 2 White won */
        int winRun = 0, winSide = 0, drawRun = 0;
        for (int ply = 0; ply < maxPlies; ply++) {
            Move list[MAX_MOVES];
            if (gen_legal(&pos, list) == 0) {
                result = pos.checkers ? (pos.side == WHITE ? 0 : 2) : 1;
                break;
            }
            pos.rootHist = pos.histCount;
            if (pos_is_draw(&pos)) { result = 1; break; }

            Move best;
            int score = search_pos(&pos, nodes, &best);
            if (best == MOVE_NONE) { result = 1; break; }
            int white = pos.side == WHITE ? score : -score;
            int isMate = score >= VALUE_MATE_IN_MAX_PLY
                      || score <= VALUE_MATED_IN_MAX_PLY;

            if (!isMate && !pos.checkers && !pos_is_capture(&pos, best)
                && move_type(best) != MT_PROMO && nrec < DG_MAX_GAME) {
                int cp = white * 100 / NnueScale;
                if (cp > 16000) cp = 16000;
                if (cp < -16000) cp = -16000;
                make_rec(&pos, cp, &recs[nrec]);
                nrec++;
            }

            /* adjudication, on the search's own verdict */
            int side = white >= winScore ? 1 : (white <= -winScore ? -1 : 0);
            if (side && side == winSide) winRun++;
            else { winRun = side ? 1 : 0; winSide = side; }
            if (winRun >= winPlies) { result = winSide > 0 ? 2 : 0; break; }
            if (ply >= drawFrom && white <= drawScore && white >= -drawScore) {
                if (++drawRun >= drawPlies) { result = 1; break; }
            } else {
                drawRun = 0;
            }

            pos_do_move(&pos, best);
            if (pos.histCount >= MAX_HIST - MAX_PLY - 16) { result = 1; break; }
        }
        if (result < 0) result = 1;      /* too long: call it a draw */

        for (int i = 0; i < nrec; i++) recs[i].pad = (uint16_t)(result + 1);
        if (nrec) fwrite(recs, sizeof(DgRec), (size_t)nrec, f);
        fflush(f);
        written += nrec;
        wins[result]++;
        played++;

        int64_t t = now_ms();
        if (t - lastReport >= 60000) {
            double sec = (double)(t - t0) / 1000.0;
            fprintf(stderr, "datagen: %lld games, %lld positions, %.0f pos/s, "
                    "W/D/B %lld/%lld/%lld, %lld openings rejected, %.0f min\n",
                    (long long)played, (long long)written, written / sec,
                    (long long)wins[2], (long long)wins[1], (long long)wins[0],
                    (long long)rejected, sec / 60.0);
            lastReport = t;
        }
    }
    fclose(f);
    double sec = (double)(now_ms() - t0) / 1000.0;
    fprintf(stderr, "datagen: done, %lld games, %lld positions in %.0f s, "
            "W/D/B %lld/%lld/%lld\n", (long long)played, (long long)written, sec,
            (long long)wins[2], (long long)wins[1], (long long)wins[0]);
    return 0;
}
