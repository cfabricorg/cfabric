// Bitmask MRV backtracking Sudoku solver — Rust port of
// examples/c/sudoku.c: same three puzzles, same boards and node counts.

static mut BOARD: [i64; 81] = [0i64; 81];
static mut ROW_MASK: [i64; 9] = [0i64; 9];
static mut COL_MASK: [i64; 9] = [0i64; 9];
static mut BOX_MASK: [i64; 9] = [0i64; 9];
static mut NODES: i64 = 0;

fn popcount9(m: i64) -> i64 {
    let mut m = m;
    let mut c: i64 = 0;
    while m != 0 {
        m = m & (m - 1);
        c += 1;
    }
    c
}

fn box_of(r: i64, c: i64) -> i64 {
    (r / 3) * 3 + (c / 3)
}

fn reset_board() {
    unsafe {
        NODES = 0;
        let mut i: usize = 0;
        while i < 81 { BOARD[i] = 0; i += 1; }
        let mut j: usize = 0;
        while j < 9 {
            ROW_MASK[j] = 0;
            COL_MASK[j] = 0;
            BOX_MASK[j] = 0;
            j += 1;
        }
    }
}

// Encodes a 9-digit row with a leading 1 sentinel so leading 0s stay intact
fn set_row(r: i64, sentinel_digits: i64) {
    let mut v = sentinel_digits;
    let mut k: i64 = 8;
    while k >= 0 {
        let d = v % 10;
        v = v / 10;
        if d != 0 {
            let bit = 1i64 << d;
            let b = box_of(r, k);
            unsafe {
                BOARD[(r * 9 + k) as usize] = d;
                ROW_MASK[r as usize] |= bit;
                COL_MASK[k as usize] |= bit;
                BOX_MASK[b as usize] |= bit;
            }
        }
        k -= 1;
    }
}

fn solve() -> i64 {
    unsafe { NODES += 1; }

    // MRV heuristic: pick empty cell with the fewest legal candidates
    let mut best_idx: i64 = -1;
    let mut best_cnt: i64 = 10;
    let mut best_avail: i64 = 0;
    let full_mask: i64 = 0x3FE; // bits 1..9

    let mut idx: i64 = 0;
    while idx < 81 {
        if unsafe { BOARD[idx as usize] } == 0 {
            let r = idx / 9;
            let c = idx % 9;
            let b = box_of(r, c);
            let used = unsafe { ROW_MASK[r as usize] | COL_MASK[c as usize] | BOX_MASK[b as usize] };
            let avail = full_mask & (!used);
            if avail == 0 { return 0; } // dead end -> prune immediately
            let cnt = popcount9(avail);
            if cnt < best_cnt {
                best_cnt = cnt;
                best_idx = idx;
                best_avail = avail;
                if cnt == 1 { break; }
            }
        }
        idx += 1;
    }

    if best_idx == -1 { return 1; } // all 81 cells filled -> solved!

    let r = best_idx / 9;
    let c = best_idx % 9;
    let b = box_of(r, c);

    let mut d: i64 = 1;
    while d < 10 {
        let bit = 1i64 << d;
        if (best_avail & bit) != 0 {
            unsafe {
                BOARD[best_idx as usize] = d;
                ROW_MASK[r as usize] |= bit;
                COL_MASK[c as usize] |= bit;
                BOX_MASK[b as usize] |= bit;
            }

            if solve() == 1 { return 1; }

            unsafe {
                BOARD[best_idx as usize] = 0;
                ROW_MASK[r as usize] ^= bit;
                COL_MASK[c as usize] ^= bit;
                BOX_MASK[b as usize] ^= bit;
            }
        }
        d += 1;
    }

    0
}

fn verify_solution() -> i64 {
    let full: i64 = 0x3FE;
    let mut r: i64 = 0;
    while r < 9 {
        let mut rm: i64 = 0;
        let mut cm: i64 = 0;
        let mut c: i64 = 0;
        while c < 9 {
            rm |= 1i64 << unsafe { BOARD[(r * 9 + c) as usize] };
            cm |= 1i64 << unsafe { BOARD[(c * 9 + r) as usize] };
            c += 1;
        }
        if rm != full || cm != full { return 0; }
        r += 1;
    }
    let mut br: i64 = 0;
    while br < 9 {
        let mut bc: i64 = 0;
        while bc < 9 {
            let mut bm: i64 = 0;
            let mut dr: i64 = 0;
            while dr < 3 {
                let mut dc: i64 = 0;
                while dc < 3 {
                    bm |= 1i64 << unsafe { BOARD[((br + dr) * 9 + (bc + dc)) as usize] };
                    dc += 1;
                }
                dr += 1;
            }
            if bm != full { return 0; }
            bc += 3;
        }
        br += 3;
    }
    1
}

fn print_board() {
    let mut r: i64 = 0;
    while r < 9 {
        let base = (r * 9) as usize;
        unsafe {
            println!("{} {} {} | {} {} {} | {} {} {}",
                     BOARD[base], BOARD[base + 1], BOARD[base + 2],
                     BOARD[base + 3], BOARD[base + 4], BOARD[base + 5],
                     BOARD[base + 6], BOARD[base + 7], BOARD[base + 8]);
        }
        if r == 2 || r == 5 {
            println!("------+-------+------");
        }
        r += 1;
    }
}

fn main() {
    // --- Puzzle 1: Classic Hard Sudoku ---
    reset_board();
    set_row(0, 1530070000i64);
    set_row(1, 1600195000i64);
    set_row(2, 1098000060i64);
    set_row(3, 1800060003i64);
    set_row(4, 1400803001i64);
    set_row(5, 1700020006i64);
    set_row(6, 1060000280i64);
    set_row(7, 1000419005i64);
    set_row(8, 1000080079i64);
    let ok1 = solve();
    println!("=== Puzzle 1 (Classic) solved: {} valid: {} nodes: {} ===",
             ok1, verify_solution(), unsafe { NODES });
    print_board();

    // --- Puzzle 2: 17-Clue Minimal Sudoku ---
    reset_board();
    set_row(0, 1000000010i64);
    set_row(1, 1400000000i64);
    set_row(2, 1020000000i64);
    set_row(3, 1000050407i64);
    set_row(4, 1008000300i64);
    set_row(5, 1001090000i64);
    set_row(6, 1300400200i64);
    set_row(7, 1050100000i64);
    set_row(8, 1000806000i64);
    let ok2 = solve();
    println!("=== Puzzle 2 (17-Clue Minimal) solved: {} valid: {} nodes: {} ===",
             ok2, verify_solution(), unsafe { NODES });
    print_board();

    // --- Puzzle 3: Arto Inkala's "World's Hardest Sudoku" (2012) ---
    reset_board();
    set_row(0, 1800000000i64);
    set_row(1, 1003600000i64);
    set_row(2, 1070090200i64);
    set_row(3, 1050007000i64);
    set_row(4, 1000045700i64);
    set_row(5, 1000100030i64);
    set_row(6, 1001000068i64);
    set_row(7, 1008500010i64);
    set_row(8, 1090000400i64);
    let ok3 = solve();
    println!("=== Puzzle 3 (World's Hardest 2012) solved: {} valid: {} nodes: {} ===",
             ok3, verify_solution(), unsafe { NODES });
    print_board();
}
