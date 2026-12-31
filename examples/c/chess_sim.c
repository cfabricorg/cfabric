/* ============================================================================
 * CFabric Example: Deterministic Chess Game Simulation (Mailbox 8x8 + Alpha-Beta)
 * Demonstrates:
 *   1. Legal chess move generation (castling, en passant, queen promotion)
 *   2. Make/unmake state transitions with check, checkmate & stalemate detection
 *   3. Negamax alpha-beta pruning search with MVV-LVA capture ordering
 *   4. Material + piece-square table evaluation and deterministic self-play
 *
 * By default stdout is strictly deterministic for cross-engine and bare-metal
 * RV64 verification. Compile with -DCHESS_SIM_SELF_TIME to also print live
 * wall-clock rates (nodes/s, plies/s).
 * ============================================================================ */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

#ifdef CHESS_SIM_SELF_TIME
#include <time.h>
#endif

#define SEARCH_DEPTH 3
#define MAX_PLIES    30
#define MAX_MOVES    192
#define INF_SCORE    100000
#define MATE_SCORE   50000

/* Piece codes: 0 empty, 1..6 White (P,N,B,R,Q,K), -1..-6 Black */
#define WP  1
#define WN  2
#define WB  3
#define WR  4
#define WQ  5
#define WK  6

/* Castling rights bits */
#define CR_WK 1u
#define CR_WQ 2u
#define CR_BK 4u
#define CR_BQ 8u

/* Move flags */
#define MF_CAPTURE   1u
#define MF_EP        2u
#define MF_PROMO_Q   4u
#define MF_CASTLE_K  8u
#define MF_CASTLE_Q  16u
#define MF_DOUBLE    32u

typedef struct {
    uint8_t from;
    uint8_t to;
    uint8_t flags;
    uint8_t pad;
    int32_t score;
} Move;

typedef struct {
    int8_t   board[64];
    int32_t  side;       /* +1 White, -1 Black */
    uint32_t castling;
    int32_t  ep_sq;      /* -1 if none, else 0..63 */
    int32_t  halfmove;
    int32_t  king_sq[2]; /* [0]=White, [1]=Black */
} Game;

typedef struct {
    int8_t   captured;
    uint8_t  pad[3];
    uint32_t castling;
    int32_t  ep_sq;
    int32_t  halfmove;
    int32_t  king_sq[2];
} Undo;

static const int32_t PIECE_VAL[7] = { 0, 100, 320, 330, 500, 900, 20000 };

/* Compact PSTs from White's perspective (a1=0 .. h8=63; flipped via sq^56 for Black) */
static const int16_t PST_PAWN[64] = {
     0,  0,  0,  0,  0,  0,  0,  0,
     5, 10, 10,-20,-20, 10, 10,  5,
     5, -5,-10,  0,  0,-10, -5,  5,
     0,  0,  0, 20, 20,  0,  0,  0,
     5,  5, 10, 25, 25, 10,  5,  5,
    10, 10, 20, 30, 30, 20, 10, 10,
    50, 50, 50, 50, 50, 50, 50, 50,
     0,  0,  0,  0,  0,  0,  0,  0
};

static const int16_t PST_KNIGHT[64] = {
   -50,-40,-30,-30,-30,-30,-40,-50,
   -40,-20,  0,  5,  5,  0,-20,-40,
   -30,  5, 10, 15, 15, 10,  5,-30,
   -30,  0, 15, 20, 20, 15,  0,-30,
   -30,  5, 15, 20, 20, 15,  5,-30,
   -30,  0, 10, 15, 15, 10,  0,-30,
   -40,-20,  0,  0,  0,  0,-20,-40,
   -50,-40,-30,-30,-30,-30,-40,-50
};

static const int16_t PST_BISHOP[64] = {
   -20,-10,-10,-10,-10,-10,-10,-20,
   -10,  5,  0,  0,  0,  0,  5,-10,
   -10, 10, 10, 10, 10, 10, 10,-10,
   -10,  0, 10, 10, 10, 10,  0,-10,
   -10,  5,  5, 10, 10,  5,  5,-10,
   -10,  0,  5, 10, 10,  5,  0,-10,
   -10,  0,  0,  0,  0,  0,  0,-10,
   -20,-10,-10,-10,-10,-10,-10,-20
};

static const int16_t PST_ROOK[64] = {
     0,  0,  5, 10, 10,  5,  0,  0,
    -5,  0,  0,  0,  0,  0,  0, -5,
    -5,  0,  0,  0,  0,  0,  0, -5,
    -5,  0,  0,  0,  0,  0,  0, -5,
    -5,  0,  0,  0,  0,  0,  0, -5,
    -5,  0,  0,  0,  0,  0,  0, -5,
     5, 10, 10, 10, 10, 10, 10,  5,
     0,  0,  0,  0,  0,  0,  0,  0
};

static const int16_t PST_QUEEN[64] = {
   -20,-10,-10, -5, -5,-10,-10,-20,
   -10,  0,  5,  0,  0,  0,  0,-10,
   -10,  5,  5,  5,  5,  5,  0,-10,
     0,  0,  5,  5,  5,  5,  0, -5,
    -5,  0,  5,  5,  5,  5,  0, -5,
   -10,  0,  5,  5,  5,  5,  0,-10,
   -10,  0,  0,  0,  0,  0,  0,-10,
   -20,-10,-10, -5, -5,-10,-10,-20
};

static const int16_t PST_KING[64] = {
    20, 30, 10,  0,  0, 10, 30, 20,
    20, 20,  0,  0,  0,  0, 20, 20,
   -10,-20,-20,-20,-20,-20,-20,-10,
   -20,-30,-30,-40,-40,-30,-30,-20,
   -30,-40,-40,-50,-50,-40,-40,-30,
   -30,-40,-40,-50,-50,-40,-40,-30,
   -30,-40,-40,-50,-50,-40,-40,-30,
   -30,-40,-40,-50,-50,-40,-40,-30
};

static const int8_t KNIGHT_DR[8] = { -2, -2, -1, -1,  1,  1,  2,  2 };
static const int8_t KNIGHT_DF[8] = { -1,  1, -2,  2, -2,  2, -1,  1 };
static const int8_t KING_DR[8]   = { -1, -1, -1,  0,  0,  1,  1,  1 };
static const int8_t KING_DF[8]   = { -1,  0,  1, -1,  1, -1,  0,  1 };
static const int8_t BISHOP_DR[4] = { -1, -1,  1,  1 };
static const int8_t BISHOP_DF[4] = { -1,  1, -1,  1 };
static const int8_t ROOK_DR[4]   = { -1,  1,  0,  0 };
static const int8_t ROOK_DF[4]   = {  0,  0, -1,  1 };

static uint64_t g_nodes = 0;

static void init_game(Game *g) {
    for (int i = 0; i < 64; i++) g->board[i] = 0;
    static const int8_t back[8] = { WR, WN, WB, WQ, WK, WB, WN, WR };
    for (int f = 0; f < 8; f++) {
        g->board[f]      = back[f];
        g->board[8 + f]  = WP;
        g->board[48 + f] = -WP;
        g->board[56 + f] = (int8_t)(-back[f]);
    }
    g->side = 1;
    g->castling = CR_WK | CR_WQ | CR_BK | CR_BQ;
    g->ep_sq = -1;
    g->halfmove = 0;
    g->king_sq[0] = 4;
    g->king_sq[1] = 60;
}

static int abs_i(int v) { return v < 0 ? -v : v; }

static int is_attacked(const Game *g, int sq, int by_side) {
    int r = sq >> 3;
    int f = sq & 7;

    /* Pawn attacks */
    int pr = r - by_side;
    if (pr >= 0 && pr < 8) {
        int pawn = by_side * WP;
        if (f > 0 && g->board[pr * 8 + f - 1] == pawn) return 1;
        if (f < 7 && g->board[pr * 8 + f + 1] == pawn) return 1;
    }

    /* Knight attacks */
    int knight = by_side * WN;
    for (int i = 0; i < 8; i++) {
        int nr = r + KNIGHT_DR[i];
        int nf = f + KNIGHT_DF[i];
        if ((unsigned)nr < 8u && (unsigned)nf < 8u) {
            if (g->board[nr * 8 + nf] == knight) return 1;
        }
    }

    /* King attacks */
    int king = by_side * WK;
    for (int i = 0; i < 8; i++) {
        int nr = r + KING_DR[i];
        int nf = f + KING_DF[i];
        if ((unsigned)nr < 8u && (unsigned)nf < 8u) {
            if (g->board[nr * 8 + nf] == king) return 1;
        }
    }

    /* Diagonal sliders: bishop / queen */
    int bishop = by_side * WB;
    int queen  = by_side * WQ;
    for (int d = 0; d < 4; d++) {
        int dr = BISHOP_DR[d], df = BISHOP_DF[d];
        int nr = r + dr, nf = f + df;
        while ((unsigned)nr < 8u && (unsigned)nf < 8u) {
            int p = g->board[nr * 8 + nf];
            if (p != 0) {
                if (p == bishop || p == queen) return 1;
                break;
            }
            nr += dr;
            nf += df;
        }
    }

    /* Orthogonal sliders: rook / queen */
    int rook = by_side * WR;
    for (int d = 0; d < 4; d++) {
        int dr = ROOK_DR[d], df = ROOK_DF[d];
        int nr = r + dr, nf = f + df;
        while ((unsigned)nr < 8u && (unsigned)nf < 8u) {
            int p = g->board[nr * 8 + nf];
            if (p != 0) {
                if (p == rook || p == queen) return 1;
                break;
            }
            nr += dr;
            nf += df;
        }
    }

    return 0;
}

static int in_check(const Game *g, int side) {
    int ks = (side > 0) ? g->king_sq[0] : g->king_sq[1];
    return is_attacked(g, ks, -side);
}

static void push_move(Move *list, int *count, int from, int to, uint32_t flags, const Game *g) {
    if (*count >= MAX_MOVES) return;
    Move *m = &list[(*count)++];
    m->from = (uint8_t)from;
    m->to = (uint8_t)to;
    m->flags = (uint8_t)flags;
    m->pad = 0;
    int32_t sc = 0;
    if (flags & MF_CAPTURE) {
        int victim = (flags & MF_EP) ? WP : abs_i((int)g->board[to]);
        int attacker = abs_i((int)g->board[from]);
        sc = 10000 + PIECE_VAL[victim] * 10 - PIECE_VAL[attacker];
    }
    if (flags & MF_PROMO_Q) sc += 9000;
    m->score = sc;
}

static void make_move(Game *g, const Move *m, Undo *u) {
    int from = m->from;
    int to = m->to;
    int8_t piece = g->board[from];
    int pt = abs_i((int)piece);
    int side = g->side;

    u->captured = g->board[to];
    u->castling = g->castling;
    u->ep_sq = g->ep_sq;
    u->halfmove = g->halfmove;
    u->king_sq[0] = g->king_sq[0];
    u->king_sq[1] = g->king_sq[1];

    g->ep_sq = -1;
    if (pt == WP || (m->flags & MF_CAPTURE)) g->halfmove = 0;
    else g->halfmove++;

    g->board[from] = 0;
    if (m->flags & MF_EP) {
        int cap_sq = to - side * 8;
        u->captured = g->board[cap_sq];
        g->board[cap_sq] = 0;
    }

    if (m->flags & MF_PROMO_Q) g->board[to] = (int8_t)(side * WQ);
    else g->board[to] = piece;

    if (pt == WK) {
        if (side > 0) {
            g->king_sq[0] = to;
            g->castling &= ~(CR_WK | CR_WQ);
        } else {
            g->king_sq[1] = to;
            g->castling &= ~(CR_BK | CR_BQ);
        }
        if (m->flags & MF_CASTLE_K) {
            g->board[to - 1] = g->board[to + 1];
            g->board[to + 1] = 0;
        } else if (m->flags & MF_CASTLE_Q) {
            g->board[to + 1] = g->board[to - 2];
            g->board[to - 2] = 0;
        }
    }

    if (m->flags & MF_DOUBLE) {
        g->ep_sq = from + side * 8;
    }

    /* Update castling rights when rooks move or are captured */
    if (from == 0 || to == 0)   g->castling &= ~CR_WQ;
    if (from == 7 || to == 7)   g->castling &= ~CR_WK;
    if (from == 56 || to == 56) g->castling &= ~CR_BQ;
    if (from == 63 || to == 63) g->castling &= ~CR_BK;

    g->side = -side;
}

static void unmake_move(Game *g, const Move *m, const Undo *u) {
    int side = -g->side;
    int from = m->from;
    int to = m->to;

    g->side = side;
    g->castling = u->castling;
    g->ep_sq = u->ep_sq;
    g->halfmove = u->halfmove;
    g->king_sq[0] = u->king_sq[0];
    g->king_sq[1] = u->king_sq[1];

    int8_t piece = g->board[to];
    if (m->flags & MF_PROMO_Q) piece = (int8_t)(side * WP);
    g->board[from] = piece;

    if (m->flags & MF_EP) {
        g->board[to] = 0;
        g->board[to - side * 8] = u->captured;
    } else {
        g->board[to] = u->captured;
    }

    if (m->flags & MF_CASTLE_K) {
        g->board[to + 1] = g->board[to - 1];
        g->board[to - 1] = 0;
    } else if (m->flags & MF_CASTLE_Q) {
        g->board[to - 2] = g->board[to + 1];
        g->board[to + 1] = 0;
    }
}

static int gen_pseudo_moves(const Game *g, Move *list) {
    int count = 0;
    int side = g->side;

    for (int sq = 0; sq < 64; sq++) {
        int8_t p = g->board[sq];
        if (p == 0 || (side > 0 ? p < 0 : p > 0)) continue;
        int pt = abs_i((int)p);
        int r = sq >> 3;
        int f = sq & 7;

        if (pt == WP) {
            int nr = r + side;
            if ((unsigned)nr < 8u) {
                int promo_rank = (side > 0) ? 7 : 0;
                int start_rank = (side > 0) ? 1 : 6;
                int to = nr * 8 + f;
                if (g->board[to] == 0) {
                    uint32_t fl = (nr == promo_rank) ? MF_PROMO_Q : 0u;
                    push_move(list, &count, sq, to, fl, g);
                    if (r == start_rank) {
                        int to2 = (nr + side) * 8 + f;
                        if (g->board[to2] == 0) {
                            push_move(list, &count, sq, to2, MF_DOUBLE, g);
                        }
                    }
                }
                for (int df = -1; df <= 1; df += 2) {
                    int nf = f + df;
                    if ((unsigned)nf >= 8u) continue;
                    int cto = nr * 8 + nf;
                    int8_t cp = g->board[cto];
                    if (cp != 0 && (side > 0 ? cp < 0 : cp > 0)) {
                        uint32_t fl = MF_CAPTURE | ((nr == promo_rank) ? MF_PROMO_Q : 0u);
                        push_move(list, &count, sq, cto, fl, g);
                    } else if (cto == g->ep_sq) {
                        push_move(list, &count, sq, cto, MF_CAPTURE | MF_EP, g);
                    }
                }
            }
        } else if (pt == WN) {
            for (int i = 0; i < 8; i++) {
                int nr = r + KNIGHT_DR[i], nf = f + KNIGHT_DF[i];
                if ((unsigned)nr >= 8u || (unsigned)nf >= 8u) continue;
                int to = nr * 8 + nf;
                int8_t tp = g->board[to];
                if (tp == 0) push_move(list, &count, sq, to, 0u, g);
                else if (side > 0 ? tp < 0 : tp > 0) push_move(list, &count, sq, to, MF_CAPTURE, g);
            }
        } else if (pt == WK) {
            for (int i = 0; i < 8; i++) {
                int nr = r + KING_DR[i], nf = f + KING_DF[i];
                if ((unsigned)nr >= 8u || (unsigned)nf >= 8u) continue;
                int to = nr * 8 + nf;
                int8_t tp = g->board[to];
                if (tp == 0) push_move(list, &count, sq, to, 0u, g);
                else if (side > 0 ? tp < 0 : tp > 0) push_move(list, &count, sq, to, MF_CAPTURE, g);
            }
            if (side > 0 && sq == 4) {
                if ((g->castling & CR_WK) && g->board[5] == 0 && g->board[6] == 0 &&
                    !is_attacked(g, 4, -1) && !is_attacked(g, 5, -1) && !is_attacked(g, 6, -1)) {
                    push_move(list, &count, 4, 6, MF_CASTLE_K, g);
                }
                if ((g->castling & CR_WQ) && g->board[3] == 0 && g->board[2] == 0 && g->board[1] == 0 &&
                    !is_attacked(g, 4, -1) && !is_attacked(g, 3, -1) && !is_attacked(g, 2, -1)) {
                    push_move(list, &count, 4, 2, MF_CASTLE_Q, g);
                }
            } else if (side < 0 && sq == 60) {
                if ((g->castling & CR_BK) && g->board[61] == 0 && g->board[62] == 0 &&
                    !is_attacked(g, 60, 1) && !is_attacked(g, 61, 1) && !is_attacked(g, 62, 1)) {
                    push_move(list, &count, 60, 62, MF_CASTLE_K, g);
                }
                if ((g->castling & CR_BQ) && g->board[59] == 0 && g->board[58] == 0 && g->board[57] == 0 &&
                    !is_attacked(g, 60, 1) && !is_attacked(g, 59, 1) && !is_attacked(g, 58, 1)) {
                    push_move(list, &count, 60, 58, MF_CASTLE_Q, g);
                }
            }
        } else {
            /* Sliders: bishop, rook, queen */
            if (pt == WB || pt == WQ) {
                for (int d = 0; d < 4; d++) {
                    int dr = BISHOP_DR[d], df = BISHOP_DF[d];
                    int nr = r + dr, nf = f + df;
                    while ((unsigned)nr < 8u && (unsigned)nf < 8u) {
                        int to = nr * 8 + nf;
                        int8_t tp = g->board[to];
                        if (tp == 0) {
                            push_move(list, &count, sq, to, 0u, g);
                        } else {
                            if (side > 0 ? tp < 0 : tp > 0) push_move(list, &count, sq, to, MF_CAPTURE, g);
                            break;
                        }
                        nr += dr;
                        nf += df;
                    }
                }
            }
            if (pt == WR || pt == WQ) {
                for (int d = 0; d < 4; d++) {
                    int dr = ROOK_DR[d], df = ROOK_DF[d];
                    int nr = r + dr, nf = f + df;
                    while ((unsigned)nr < 8u && (unsigned)nf < 8u) {
                        int to = nr * 8 + nf;
                        int8_t tp = g->board[to];
                        if (tp == 0) {
                            push_move(list, &count, sq, to, 0u, g);
                        } else {
                            if (side > 0 ? tp < 0 : tp > 0) push_move(list, &count, sq, to, MF_CAPTURE, g);
                            break;
                        }
                        nr += dr;
                        nf += df;
                    }
                }
            }
        }
    }
    return count;
}

static int32_t evaluate(const Game *g) {
    int32_t score = 0;
    for (int sq = 0; sq < 64; sq++) {
        int8_t p = g->board[sq];
        if (p == 0) continue;
        int pt = abs_i((int)p);
        int psq = (p > 0) ? sq : (sq ^ 56);
        int32_t val = PIECE_VAL[pt];
        switch (pt) {
        case WP: val += PST_PAWN[psq];   break;
        case WN: val += PST_KNIGHT[psq]; break;
        case WB: val += PST_BISHOP[psq]; break;
        case WR: val += PST_ROOK[psq];   break;
        case WQ: val += PST_QUEEN[psq];  break;
        case WK: val += PST_KING[psq];   break;
        default: break;
        }
        score += (p > 0) ? val : -val;
    }
    return (g->side > 0) ? score : -score;
}

static void pick_best_move(Move *list, int count, int idx) {
    int best = idx;
    int32_t best_sc = list[idx].score;
    for (int i = idx + 1; i < count; i++) {
        if (list[i].score > best_sc) {
            best_sc = list[i].score;
            best = i;
        }
    }
    if (best != idx) {
        Move tmp = list[idx];
        list[idx] = list[best];
        list[best] = tmp;
    }
}

static int32_t alphabeta(Game *g, int depth, int32_t alpha, int32_t beta, int ply) {
    g_nodes++;
    if (depth <= 0) return evaluate(g);

    Move moves[MAX_MOVES];
    int count = gen_pseudo_moves(g, moves);
    int legal = 0;
    Undo u;

    for (int i = 0; i < count; i++) {
        pick_best_move(moves, count, i);
        make_move(g, &moves[i], &u);
        if (in_check(g, -g->side)) {
            unmake_move(g, &moves[i], &u);
            continue;
        }
        legal++;
        int32_t sc = -alphabeta(g, depth - 1, -beta, -alpha, ply + 1);
        unmake_move(g, &moves[i], &u);
        if (sc >= beta) return beta;
        if (sc > alpha) alpha = sc;
    }

    if (legal == 0) {
        if (in_check(g, g->side)) return -(MATE_SCORE - ply);
        return 0; /* stalemate */
    }
    return alpha;
}

static int find_best_move(Game *g, int depth, Move *out_best) {
    Move moves[MAX_MOVES];
    int count = gen_pseudo_moves(g, moves);
    int found = 0;
    int32_t best_sc = -INF_SCORE;
    Undo u;

    for (int i = 0; i < count; i++) {
        pick_best_move(moves, count, i);
        make_move(g, &moves[i], &u);
        if (in_check(g, -g->side)) {
            unmake_move(g, &moves[i], &u);
            continue;
        }
        int32_t sc = -alphabeta(g, depth - 1, -INF_SCORE, -best_sc, 1);
        unmake_move(g, &moves[i], &u);
        if (!found || sc > best_sc) {
            best_sc = sc;
            *out_best = moves[i];
            found = 1;
        }
    }
    return found;
}

static uint64_t hash_board(const Game *g) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (int i = 0; i < 64; i++) {
        h ^= (uint64_t)(uint8_t)g->board[i];
        h *= 0x100000001b3ULL;
    }
    h ^= (uint64_t)(g->side + 2);
    h *= 0x100000001b3ULL;
    h ^= (uint64_t)g->castling;
    h *= 0x100000001b3ULL;
    h ^= (uint64_t)(g->ep_sq + 2);
    h *= 0x100000001b3ULL;
    return h;
}

int main(void) {
#ifdef CHESS_SIM_SELF_TIME
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
#endif

    Game g;
    init_game(&g);
    g_nodes = 0;

    int plies = 0;
    int captures = 0;
    int checks = 0;
    int result = 0; /* 0=ply-cap draw, 1=White mate, 2=Black mate, 3=stalemate/50-move */

    for (int p = 0; p < MAX_PLIES; p++) {
        if (g.halfmove >= 100) {
            result = 3;
            break;
        }
        Move best;
        if (!find_best_move(&g, SEARCH_DEPTH, &best)) {
            if (in_check(&g, g.side)) result = (g.side > 0) ? 2 : 1;
            else result = 3;
            break;
        }
        Undo u;
        make_move(&g, &best, &u);
        plies++;
        if (best.flags & MF_CAPTURE) captures++;
        if (in_check(&g, g.side)) checks++;
    }

    uint64_t bhash = hash_board(&g);
    printf("Chess Sim: plies=%d result=%d nodes=%llu captures=%d checks=%d board_hash=%llu\n",
           plies, result, (unsigned long long)g_nodes, captures, checks,
           (unsigned long long)bhash);

#ifdef CHESS_SIM_SELF_TIME
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double sec = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) * 1e-9;
    if (sec > 0.0) {
        fprintf(stderr, "Self-time: %.3f ms | %.0f nodes/s (NPS) | %.1f plies/s\n",
                sec * 1000.0, (double)g_nodes / sec, (double)plies / sec);
    }
#endif

    return 0;
}
