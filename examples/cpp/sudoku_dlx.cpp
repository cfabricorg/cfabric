/* ============================================================================
 * CFabric Example: Advanced Sudoku Solvers
 * C++ port of examples/c/sudoku_dlx.c (algorithm and output identical).
 *   Engine 1: Donald Knuth's Algorithm X / Dancing Links (DLX) Exact Cover
 *   Engine 2: Constraint Propagation (Naked + Hidden Singles) + Digit/Cell Forcing Chains
 *
 * Benchmark Puzzles:
 *   1. Arto Inkala's 2012 "World's Hardest Sudoku"
 *   2. Arto Inkala's 2006 "AI Escargot"
 *   3. "Easter Monster" (21 clues, rated SE 11.6)
 *   4. "Platinum Blonde" (21 clues, notoriously hard for backtracking)
 * ============================================================================ */
#include <cstdio>
#include <cstdint>

/* --- Shared Puzzle Board (81 cells) --- */
static int64_t PUZZLE[81];
static int64_t SOLVED[81];

/* ============================================================================
 * ENGINE 1: KNUTH'S DANCING LINKS (DLX) — 324-Column Exact Cover Matrix
 *   Columns 1..81:    Cell (r, c) has a digit
 *   Columns 82..162:  Row r has digit d
 *   Columns 163..243: Col c has digit d
 *   Columns 244..324: Box b has digit d
 *   Header root = 0; max nodes = 325 headers + 729 * 4 = 3241
 * ============================================================================ */
#define MAX_DLX 3400
static int64_t DLX_L[MAX_DLX];
static int64_t DLX_R[MAX_DLX];
static int64_t DLX_U[MAX_DLX];
static int64_t DLX_D[MAX_DLX];
static int64_t DLX_COL[MAX_DLX];
static int64_t DLX_SZ[326];
static int64_t DLX_ROW[MAX_DLX];
static int64_t DLX_ANS[81];
static int64_t DLX_NEXT = 0;
static int64_t DLX_NODES = 0;

static int64_t box_of(int64_t r, int64_t c) {
    return (r / 3) * 3 + (c / 3);
}

static void reset_puzzle() {
    for (int64_t i = 0; i < 81; i++) {
        PUZZLE[i] = 0;
        SOLVED[i] = 0;
    }
}

static void set_row(int64_t r, int64_t sentinel_digits) {
    int64_t v = sentinel_digits;
    for (int64_t k = 8; k >= 0; k--) {
        PUZZLE[r * 9 + k] = v % 10;
        v = v / 10;
    }
}

static void dlx_init() {
    DLX_NODES = 0;
    for (int64_t i = 0; i < 325; i++) {
        DLX_L[i] = i - 1;
        DLX_R[i] = i + 1;
        DLX_U[i] = i;
        DLX_D[i] = i;
        DLX_COL[i] = i;
        DLX_SZ[i] = 0;
        DLX_ROW[i] = -1;
    }
    DLX_L[0] = 324;
    DLX_R[324] = 0;
    DLX_NEXT = 325;
}

static void dlx_add_row(int64_t r, int64_t c, int64_t d) {
    int64_t b = box_of(r, c);
    int64_t cols[4];
    cols[0] = 1 + r * 9 + c;
    cols[1] = 82 + r * 9 + d;
    cols[2] = 163 + c * 9 + d;
    cols[3] = 244 + b * 9 + d;
    int64_t row_code = r * 81 + c * 9 + d;

    int64_t base = DLX_NEXT;
    DLX_NEXT = base + 4;

    for (int64_t k = 0; k < 4; k++) {
        int64_t n = base + k;
        DLX_R[n] = base + ((k + 1) & 3);
        DLX_L[n] = base + ((k + 3) & 3);
        int64_t col = cols[k];
        int64_t u = DLX_U[col];
        DLX_D[u] = n;
        DLX_U[n] = u;
        DLX_D[n] = col;
        DLX_U[col] = n;
        DLX_COL[n] = col;
        DLX_ROW[n] = row_code;
        DLX_SZ[col]++;
    }
}

static void dlx_cover(int64_t c) {
    int64_t lc = DLX_L[c];
    int64_t rc = DLX_R[c];
    DLX_R[lc] = rc;
    DLX_L[rc] = lc;
    for (int64_t i = DLX_D[c]; i != c; i = DLX_D[i]) {
        for (int64_t j = DLX_R[i]; j != i; j = DLX_R[j]) {
            int64_t uj = DLX_U[j];
            int64_t dj = DLX_D[j];
            DLX_D[uj] = dj;
            DLX_U[dj] = uj;
            DLX_SZ[DLX_COL[j]]--;
        }
    }
}

static void dlx_uncover(int64_t c) {
    for (int64_t i = DLX_U[c]; i != c; i = DLX_U[i]) {
        for (int64_t j = DLX_L[i]; j != i; j = DLX_L[j]) {
            DLX_SZ[DLX_COL[j]]++;
            int64_t uj = DLX_U[j];
            int64_t dj = DLX_D[j];
            DLX_D[uj] = j;
            DLX_U[dj] = j;
        }
    }
    int64_t lc = DLX_L[c];
    int64_t rc = DLX_R[c];
    DLX_R[lc] = c;
    DLX_L[rc] = c;
}

static int64_t dlx_search(int64_t depth) {
    DLX_NODES++;

    if (DLX_R[0] == 0) {
        for (int64_t k = 0; k < depth; k++) {
            int64_t rc = DLX_ANS[k];
            int64_t r = rc / 81;
            int64_t rem = rc % 81;
            int64_t c = rem / 9;
            int64_t d = rem % 9;
            SOLVED[r * 9 + c] = d + 1;
        }
        return 1;
    }

    int64_t best_c = DLX_R[0];
    int64_t best_s = DLX_SZ[best_c];
    for (int64_t c = DLX_R[best_c]; c != 0; c = DLX_R[c]) {
        int64_t s = DLX_SZ[c];
        if (s < best_s) {
            best_s = s;
            best_c = c;
            if (s <= 1) break;
        }
    }

    if (best_s == 0) return 0;

    dlx_cover(best_c);
    for (int64_t r = DLX_D[best_c]; r != best_c; r = DLX_D[r]) {
        DLX_ANS[depth] = DLX_ROW[r];
        for (int64_t j = DLX_R[r]; j != r; j = DLX_R[j]) {
            dlx_cover(DLX_COL[j]);
        }

        if (dlx_search(depth + 1) == 1) return 1;

        for (int64_t j = DLX_L[r]; j != r; j = DLX_L[j]) {
            dlx_uncover(DLX_COL[j]);
        }
    }

    dlx_uncover(best_c);
    return 0;
}

static int64_t solve_dlx() {
    dlx_init();
    int64_t row_m[9];
    int64_t col_m[9];
    int64_t box_m[9];
    for (int64_t i = 0; i < 9; i++) {
        row_m[i] = 0;
        col_m[i] = 0;
        box_m[i] = 0;
    }
    for (int64_t idx = 0; idx < 81; idx++) {
        int64_t v = PUZZLE[idx];
        if (v != 0) {
            int64_t r = idx / 9;
            int64_t c = idx % 9;
            int64_t d = v - 1;
            int64_t b = box_of(r, c);
            int64_t bit = 1LL << d;
            row_m[r] |= bit;
            col_m[c] |= bit;
            box_m[b] |= bit;
            SOLVED[idx] = v;
        }
    }

    for (int64_t r = 0; r < 9; r++) {
        for (int64_t c = 0; c < 9; c++) {
            if (PUZZLE[r * 9 + c] == 0) {
                int64_t used = row_m[r] | col_m[c] | box_m[box_of(r, c)];
                for (int64_t d = 0; d < 9; d++) {
                    if ((used & (1LL << d)) == 0) {
                        dlx_add_row(r, c, d);
                    }
                }
            }
        }
    }

    for (int64_t idx = 0; idx < 81; idx++) {
        int64_t v = PUZZLE[idx];
        if (v != 0) {
            int64_t r = idx / 9;
            int64_t c = idx % 9;
            int64_t d = v - 1;
            int64_t b = box_of(r, c);
            dlx_cover(1 + r * 9 + c);
            dlx_cover(82 + r * 9 + d);
            dlx_cover(163 + c * 9 + d);
            dlx_cover(244 + b * 9 + d);
        }
    }

    return dlx_search(0);
}

/* ============================================================================
 * ENGINE 2: CONSTRAINT PROPAGATION + DIGIT FORCING CHAINS (Human-Style Logic)
 * ============================================================================ */
static int64_t PEERS[81 * 20];
static int64_t UNITS[27 * 9];
static int64_t CAND[81];
static int64_t SCRATCH[81];
static int64_t UNION_GRID[81];
static int64_t FC_ELIMS = 0;
static int64_t FC_CELL_VERITY = 0;
static int64_t FC_SINGLES = 0;
static int64_t FC_HIDDEN = 0;

static void init_topology() {
    int64_t u = 0;
    for (int64_t r = 0; r < 9; r++) {
        for (int64_t c = 0; c < 9; c++) UNITS[u * 9 + c] = r * 9 + c;
        u++;
    }
    for (int64_t c = 0; c < 9; c++) {
        for (int64_t r = 0; r < 9; r++) UNITS[u * 9 + r] = r * 9 + c;
        u++;
    }
    for (int64_t br = 0; br < 9; br += 3) {
        for (int64_t bc = 0; bc < 9; bc += 3) {
            int64_t k = 0;
            for (int64_t dr = 0; dr < 3; dr++) {
                for (int64_t dc = 0; dc < 3; dc++) {
                    UNITS[u * 9 + k] = (br + dr) * 9 + (bc + dc);
                    k++;
                }
            }
            u++;
        }
    }
    for (int64_t idx = 0; idx < 81; idx++) {
        int64_t r = idx / 9;
        int64_t c = idx % 9;
        int64_t b = box_of(r, c);
        int64_t p = 0;
        for (int64_t j = 0; j < 81; j++) {
            if (j != idx) {
                int64_t jr = j / 9;
                int64_t jc = j % 9;
                if (jr == r || jc == c || box_of(jr, jc) == b) {
                    PEERS[idx * 20 + p] = j;
                    p++;
                }
            }
        }
    }
}

static int64_t assign_in(int64_t *grid, int64_t cell, int64_t bit) {
    grid[cell] = bit;
    int64_t base = cell * 20;
    for (int64_t k = 0; k < 20; k++) {
        int64_t p = PEERS[base + k];
        int64_t old = grid[p];
        if ((old & bit) != 0) {
            int64_t nw = old ^ bit;
            if (nw == 0) return 0;
            grid[p] = nw;
        }
    }
    return 1;
}

static int64_t propagate_grid(int64_t *grid, int64_t track_stats) {
    int64_t changed = 1;
    while (changed != 0) {
        changed = 0;
        /* 1. Naked Singles */
        for (int64_t i = 0; i < 81; i++) {
            int64_t m = grid[i];
            if (m == 0) return 0;
            if ((m & (m - 1)) == 0) {
                int64_t base = i * 20;
                for (int64_t k = 0; k < 20; k++) {
                    int64_t p = PEERS[base + k];
                    int64_t old = grid[p];
                    if ((old & m) != 0) {
                        int64_t nw = old ^ m;
                        if (nw == 0) return 0;
                        grid[p] = nw;
                        changed = 1;
                        if (track_stats == 1 && (nw & (nw - 1)) == 0) {
                            FC_SINGLES++;
                        }
                    }
                }
            }
        }

        /* 2. Hidden Singles across all 27 units */
        for (int64_t u = 0; u < 27; u++) {
            int64_t ubase = u * 9;
            for (int64_t d = 0; d < 9; d++) {
                int64_t bit = 1LL << d;
                int64_t cnt = 0;
                int64_t pos = -1;
                for (int64_t k = 0; k < 9; k++) {
                    int64_t cell = UNITS[ubase + k];
                    if ((grid[cell] & bit) != 0) {
                        cnt++;
                        pos = cell;
                        if (cnt > 1) break;
                    }
                }
                if (cnt == 0) return 0;
                if (cnt == 1 && grid[pos] != bit) {
                    if (assign_in(grid, pos, bit) == 0) return 0;
                    changed = 1;
                    if (track_stats == 1) FC_HIDDEN++;
                }
            }
        }
    }
    return 1;
}

static int64_t run_digit_forcing_chains() {
    int64_t progress = 1;
    while (progress != 0) {
        progress = 0;
        if (propagate_grid(CAND, 1) == 0) return 0;
        for (int64_t i = 0; i < 81; i++) {
            int64_t m = CAND[i];
            if ((m & (m - 1)) != 0) {
                for (int64_t k = 0; k < 81; k++) UNION_GRID[k] = 0;
                int64_t valid_branches = 0;
                int64_t eliminated = 0;
                for (int64_t d = 0; d < 9; d++) {
                    int64_t bit = 1LL << d;
                    if ((CAND[i] & bit) != 0) {
                        for (int64_t k = 0; k < 81; k++) SCRATCH[k] = CAND[k];
                        int64_t ok = assign_in(SCRATCH, i, bit);
                        if (ok == 1) ok = propagate_grid(SCRATCH, 0);
                        if (ok == 0) {
                            CAND[i] ^= bit;
                            FC_ELIMS++;
                            eliminated = 1;
                            if (CAND[i] == 0) return 0;
                            if (propagate_grid(CAND, 1) == 0) return 0;
                            progress = 1;
                            break;
                        } else {
                            valid_branches++;
                            for (int64_t k = 0; k < 81; k++) {
                                UNION_GRID[k] |= SCRATCH[k];
                            }
                        }
                    }
                }
                if (eliminated == 0 && valid_branches >= 2) {
                    int64_t changed_here = 0;
                    for (int64_t k = 0; k < 81; k++) {
                        int64_t common = CAND[k] & UNION_GRID[k];
                        if (common != CAND[k]) {
                            CAND[k] = common;
                            FC_CELL_VERITY++;
                            changed_here = 1;
                        }
                    }
                    if (changed_here == 1) {
                        if (propagate_grid(CAND, 1) == 0) return 0;
                        progress = 1;
                    }
                }
            }
        }
    }
    return 1;
}

static int64_t analyze_with_forcing_chains() {
    FC_ELIMS = 0;
    FC_CELL_VERITY = 0;
    FC_SINGLES = 0;
    FC_HIDDEN = 0;
    for (int64_t i = 0; i < 81; i++) CAND[i] = 0x1FF;
    for (int64_t i = 0; i < 81; i++) {
        int64_t v = PUZZLE[i];
        if (v != 0) assign_in(CAND, i, 1LL << (v - 1));
    }
    run_digit_forcing_chains();
    int64_t s = 0;
    for (int64_t i = 0; i < 81; i++) {
        int64_t m = CAND[i];
        if (m != 0 && (m & (m - 1)) == 0) s++;
    }
    return s;
}

static int64_t verify_solution() {
    int64_t full = 0x3FE;
    for (int64_t r = 0; r < 9; r++) {
        int64_t rm = 0;
        int64_t cm = 0;
        for (int64_t c = 0; c < 9; c++) {
            rm |= 1LL << SOLVED[r * 9 + c];
            cm |= 1LL << SOLVED[c * 9 + r];
        }
        if (rm != full || cm != full) return 0;
    }
    for (int64_t br = 0; br < 9; br += 3) {
        for (int64_t bc = 0; bc < 9; bc += 3) {
            int64_t bm = 0;
            for (int64_t dr = 0; dr < 3; dr++) {
                for (int64_t dc = 0; dc < 3; dc++) {
                    bm |= 1LL << SOLVED[(br + dr) * 9 + (bc + dc)];
                }
            }
            if (bm != full) return 0;
        }
    }
    for (int64_t i = 0; i < 81; i++) {
        if (PUZZLE[i] != 0 && SOLVED[i] != PUZZLE[i]) return 0;
    }
    return 1;
}

static void print_board() {
    for (int64_t r = 0; r < 9; r++) {
        int64_t base = r * 9;
        std::printf("%lld %lld %lld | %lld %lld %lld | %lld %lld %lld\n",
               (long long)SOLVED[base + 0], (long long)SOLVED[base + 1], (long long)SOLVED[base + 2],
               (long long)SOLVED[base + 3], (long long)SOLVED[base + 4], (long long)SOLVED[base + 5],
               (long long)SOLVED[base + 6], (long long)SOLVED[base + 7], (long long)SOLVED[base + 8]);
        if (r == 2 || r == 5) {
            std::printf("------+-------+------\n");
        }
    }
}

int main() {
    init_topology();

    /* 1. Arto Inkala's 2012 "World's Hardest Sudoku" */
    reset_puzzle();
    set_row(0, 1800000000LL);
    set_row(1, 1003600000LL);
    set_row(2, 1070090200LL);
    set_row(3, 1050007000LL);
    set_row(4, 1000045700LL);
    set_row(5, 1000100030LL);
    set_row(6, 1001000068LL);
    set_row(7, 1008500010LL);
    set_row(8, 1090000400LL);
    int64_t ok = solve_dlx();
    int64_t fc_cells = analyze_with_forcing_chains();
    std::printf("=== 1. Arto Inkala 2012 (World's Hardest) ===\n");
    std::printf("  DLX solved: %lld | valid: %lld | DLX search nodes: %lld\n",
           (long long)ok, (long long)verify_solution(), (long long)DLX_NODES);
    std::printf("  Forcing-Chain logic: cells resolved: %lld / 81 | contradiction: %lld | verity: %lld | singles: %lld | hidden: %lld\n",
           (long long)fc_cells, (long long)FC_ELIMS, (long long)FC_CELL_VERITY,
           (long long)FC_SINGLES, (long long)FC_HIDDEN);
    print_board();

    /* 2. Arto Inkala's 2006 "AI Escargot" */
    reset_puzzle();
    set_row(0, 1100007090LL);
    set_row(1, 1030020008LL);
    set_row(2, 1009600500LL);
    set_row(3, 1005300900LL);
    set_row(4, 1010080002LL);
    set_row(5, 1600004000LL);
    set_row(6, 1300000010LL);
    set_row(7, 1040000007LL);
    set_row(8, 1007000300LL);
    ok = solve_dlx();
    fc_cells = analyze_with_forcing_chains();
    std::printf("=== 2. AI Escargot (2006) ===\n");
    std::printf("  DLX solved: %lld | valid: %lld | DLX search nodes: %lld\n",
           (long long)ok, (long long)verify_solution(), (long long)DLX_NODES);
    std::printf("  Forcing-Chain logic: cells resolved: %lld / 81 | contradiction: %lld | verity: %lld | singles: %lld | hidden: %lld\n",
           (long long)fc_cells, (long long)FC_ELIMS, (long long)FC_CELL_VERITY,
           (long long)FC_SINGLES, (long long)FC_HIDDEN);

    /* 3. Easter Monster (21 clues, SE 11.6) */
    reset_puzzle();
    set_row(0, 1100000002LL);
    set_row(1, 1090400050LL);
    set_row(2, 1006000700LL);
    set_row(3, 1050903000LL);
    set_row(4, 1000070000LL);
    set_row(5, 1000850040LL);
    set_row(6, 1700000600LL);
    set_row(7, 1030009080LL);
    set_row(8, 1002000001LL);
    ok = solve_dlx();
    fc_cells = analyze_with_forcing_chains();
    std::printf("=== 3. Easter Monster (SE 11.6) ===\n");
    std::printf("  DLX solved: %lld | valid: %lld | DLX search nodes: %lld\n",
           (long long)ok, (long long)verify_solution(), (long long)DLX_NODES);
    std::printf("  Forcing-Chain logic: cells resolved: %lld / 81 | contradiction: %lld | verity: %lld | singles: %lld | hidden: %lld\n",
           (long long)fc_cells, (long long)FC_ELIMS, (long long)FC_CELL_VERITY,
           (long long)FC_SINGLES, (long long)FC_HIDDEN);

    /* 4. Platinum Blonde (21 clues, notorious backtracking killer) */
    reset_puzzle();
    set_row(0, 1000000012LL);
    set_row(1, 1000000003LL);
    set_row(2, 1002300400LL);
    set_row(3, 1001800005LL);
    set_row(4, 1060070800LL);
    set_row(5, 1000009000LL);
    set_row(6, 1008500000LL);
    set_row(7, 1900040500LL);
    set_row(8, 1470006000LL);
    ok = solve_dlx();
    fc_cells = analyze_with_forcing_chains();
    std::printf("=== 4. Platinum Blonde ===\n");
    std::printf("  DLX solved: %lld | valid: %lld | DLX search nodes: %lld\n",
           (long long)ok, (long long)verify_solution(), (long long)DLX_NODES);
    std::printf("  Forcing-Chain logic: cells resolved: %lld / 81 | contradiction: %lld | verity: %lld | singles: %lld | hidden: %lld\n",
           (long long)fc_cells, (long long)FC_ELIMS, (long long)FC_CELL_VERITY,
           (long long)FC_SINGLES, (long long)FC_HIDDEN);

    return 0;
}
