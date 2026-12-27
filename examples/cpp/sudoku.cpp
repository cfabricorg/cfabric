/* ============================================================================
 * CFabric Example: Bitmask MRV Backtracking Sudoku Solver
 * C++ port of examples/c/sudoku.c (algorithm and output identical).
 * Uses: static global arrays, bitwise constraint masks, MRV (Minimum
 * Remaining Values) heuristic, and recursive backtracking.
 * ============================================================================ */
#include <cstdio>
#include <cstdint>

static int64_t BOARD[81];
static int64_t ROW_MASK[9];
static int64_t COL_MASK[9];
static int64_t BOX_MASK[9];
static int64_t NODES = 0;

static int64_t popcount9(int64_t m) {
    int64_t c = 0;
    while (m != 0) {
        m = m & (m - 1);
        c++;
    }
    return c;
}

static int64_t box_of(int64_t r, int64_t c) {
    return (r / 3) * 3 + (c / 3);
}

static void reset_board() {
    NODES = 0;
    for (int64_t i = 0; i < 81; i++) BOARD[i] = 0;
    for (int64_t i = 0; i < 9; i++) {
        ROW_MASK[i] = 0;
        COL_MASK[i] = 0;
        BOX_MASK[i] = 0;
    }
}

/* Encodes a 9-digit row with a leading 1 sentinel so leading 0s stay intact */
static void set_row(int64_t r, int64_t sentinel_digits) {
    int64_t v = sentinel_digits;
    for (int64_t k = 8; k >= 0; k--) {
        int64_t d = v % 10;
        v = v / 10;
        if (d != 0) {
            BOARD[r * 9 + k] = d;
            int64_t bit = 1LL << d;
            ROW_MASK[r] |= bit;
            COL_MASK[k] |= bit;
            int64_t b = box_of(r, k);
            BOX_MASK[b] |= bit;
        }
    }
}

static int64_t solve() {
    NODES++;

    /* MRV heuristic: pick empty cell with the fewest legal candidates */
    int64_t best_idx = -1;
    int64_t best_cnt = 10;
    int64_t best_avail = 0;
    int64_t full_mask = 0x3FE; /* bits 1..9 */

    for (int64_t idx = 0; idx < 81; idx++) {
        if (BOARD[idx] == 0) {
            int64_t r = idx / 9;
            int64_t c = idx % 9;
            int64_t b = box_of(r, c);
            int64_t used = ROW_MASK[r] | COL_MASK[c] | BOX_MASK[b];
            int64_t avail = full_mask & (~used);
            if (avail == 0) return 0; /* dead end -> prune immediately */
            int64_t cnt = popcount9(avail);
            if (cnt < best_cnt) {
                best_cnt = cnt;
                best_idx = idx;
                best_avail = avail;
                if (cnt == 1) break;
            }
        }
    }

    if (best_idx == -1) return 1; /* all 81 cells filled -> solved! */

    int64_t r = best_idx / 9;
    int64_t c = best_idx % 9;
    int64_t b = box_of(r, c);

    for (int64_t d = 1; d < 10; d++) {
        int64_t bit = 1LL << d;
        if ((best_avail & bit) != 0) {
            BOARD[best_idx] = d;
            ROW_MASK[r] |= bit;
            COL_MASK[c] |= bit;
            BOX_MASK[b] |= bit;

            if (solve() == 1) return 1;

            BOARD[best_idx] = 0;
            ROW_MASK[r] ^= bit;
            COL_MASK[c] ^= bit;
            BOX_MASK[b] ^= bit;
        }
    }

    return 0;
}

static int64_t verify_solution() {
    int64_t full = 0x3FE;
    for (int64_t r = 0; r < 9; r++) {
        int64_t rm = 0;
        int64_t cm = 0;
        for (int64_t c = 0; c < 9; c++) {
            rm |= 1LL << BOARD[r * 9 + c];
            cm |= 1LL << BOARD[c * 9 + r];
        }
        if (rm != full || cm != full) return 0;
    }
    for (int64_t br = 0; br < 9; br += 3) {
        for (int64_t bc = 0; bc < 9; bc += 3) {
            int64_t bm = 0;
            for (int64_t dr = 0; dr < 3; dr++) {
                for (int64_t dc = 0; dc < 3; dc++) {
                    bm |= 1LL << BOARD[(br + dr) * 9 + (bc + dc)];
                }
            }
            if (bm != full) return 0;
        }
    }
    return 1;
}

static void print_board() {
    for (int64_t r = 0; r < 9; r++) {
        int64_t base = r * 9;
        std::printf("%lld %lld %lld | %lld %lld %lld | %lld %lld %lld\n",
               (long long)BOARD[base + 0], (long long)BOARD[base + 1], (long long)BOARD[base + 2],
               (long long)BOARD[base + 3], (long long)BOARD[base + 4], (long long)BOARD[base + 5],
               (long long)BOARD[base + 6], (long long)BOARD[base + 7], (long long)BOARD[base + 8]);
        if (r == 2 || r == 5) {
            std::printf("------+-------+------\n");
        }
    }
}

int main() {
    /* --- Puzzle 1: Classic Hard Sudoku --- */
    reset_board();
    set_row(0, 1530070000LL);
    set_row(1, 1600195000LL);
    set_row(2, 1098000060LL);
    set_row(3, 1800060003LL);
    set_row(4, 1400803001LL);
    set_row(5, 1700020006LL);
    set_row(6, 1060000280LL);
    set_row(7, 1000419005LL);
    set_row(8, 1000080079LL);
    int64_t ok1 = solve();
    std::printf("=== Puzzle 1 (Classic) solved: %lld valid: %lld nodes: %lld ===\n",
           (long long)ok1, (long long)verify_solution(), (long long)NODES);
    print_board();

    /* --- Puzzle 2: 17-Clue Minimal Sudoku --- */
    reset_board();
    set_row(0, 1000000010LL);
    set_row(1, 1400000000LL);
    set_row(2, 1020000000LL);
    set_row(3, 1000050407LL);
    set_row(4, 1008000300LL);
    set_row(5, 1001090000LL);
    set_row(6, 1300400200LL);
    set_row(7, 1050100000LL);
    set_row(8, 1000806000LL);
    int64_t ok2 = solve();
    std::printf("=== Puzzle 2 (17-Clue Minimal) solved: %lld valid: %lld nodes: %lld ===\n",
           (long long)ok2, (long long)verify_solution(), (long long)NODES);
    print_board();

    /* --- Puzzle 3: Arto Inkala's "World's Hardest Sudoku" (2012) --- */
    reset_board();
    set_row(0, 1800000000LL);
    set_row(1, 1003600000LL);
    set_row(2, 1070090200LL);
    set_row(3, 1050007000LL);
    set_row(4, 1000045700LL);
    set_row(5, 1000100030LL);
    set_row(6, 1001000068LL);
    set_row(7, 1008500010LL);
    set_row(8, 1090000400LL);
    int64_t ok3 = solve();
    std::printf("=== Puzzle 3 (World's Hardest 2012) solved: %lld valid: %lld nodes: %lld ===\n",
           (long long)ok3, (long long)verify_solution(), (long long)NODES);
    print_board();

    return 0;
}
