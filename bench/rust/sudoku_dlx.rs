// Advanced Sudoku solvers — Rust port of examples/c/sudoku_dlx.c:
//   Engine 1: Knuth's Algorithm X / Dancing Links (DLX) exact cover
//   Engine 2: Constraint propagation + digit/cell forcing chains
// Same four hard puzzles, same nodes/summary lines and solved boards.

// --- Shared puzzle board (81 cells) ---
static mut PUZZLE: [i64; 81] = [0i64; 81];
static mut SOLVED: [i64; 81] = [0i64; 81];

// ============================================================================
// ENGINE 1: KNUTH'S DANCING LINKS (DLX) — 324-column exact cover matrix
// ============================================================================
const MAX_DLX: usize = 3400;
static mut DLX_L: [i64; MAX_DLX] = [0i64; MAX_DLX];
static mut DLX_R: [i64; MAX_DLX] = [0i64; MAX_DLX];
static mut DLX_U: [i64; MAX_DLX] = [0i64; MAX_DLX];
static mut DLX_D: [i64; MAX_DLX] = [0i64; MAX_DLX];
static mut DLX_COL: [i64; MAX_DLX] = [0i64; MAX_DLX];
static mut DLX_SZ: [i64; 326] = [0i64; 326];
static mut DLX_ROW: [i64; MAX_DLX] = [0i64; MAX_DLX];
static mut DLX_ANS: [i64; 81] = [0i64; 81];
static mut DLX_NEXT: i64 = 0;
static mut DLX_NODES: i64 = 0;

fn box_of(r: i64, c: i64) -> i64 {
    (r / 3) * 3 + (c / 3)
}

fn reset_puzzle() {
    unsafe {
        let mut i: usize = 0;
        while i < 81 {
            PUZZLE[i] = 0;
            SOLVED[i] = 0;
            i += 1;
        }
    }
}

fn set_row(r: i64, sentinel_digits: i64) {
    let mut v = sentinel_digits;
    let mut k: i64 = 8;
    while k >= 0 {
        unsafe {
            PUZZLE[(r * 9 + k) as usize] = v % 10;
        }
        v = v / 10;
        k -= 1;
    }
}

fn dlx_init() {
    unsafe {
        DLX_NODES = 0;
        let mut i: usize = 0;
        while i < 325 {
            let iv = i as i64;
            DLX_L[i] = iv - 1;
            DLX_R[i] = iv + 1;
            DLX_U[i] = iv;
            DLX_D[i] = iv;
            DLX_COL[i] = iv;
            DLX_SZ[i] = 0;
            DLX_ROW[i] = -1;
            i += 1;
        }
        DLX_L[0] = 324;
        DLX_R[324] = 0;
        DLX_NEXT = 325;
    }
}

fn dlx_add_row(r: i64, c: i64, d: i64) {
    let b = box_of(r, c);
    let mut cols: [i64; 4] = [0i64; 4];
    cols[0] = 1 + r * 9 + c;
    cols[1] = 82 + r * 9 + d;
    cols[2] = 163 + c * 9 + d;
    cols[3] = 244 + b * 9 + d;
    let row_code = r * 81 + c * 9 + d;

    unsafe {
        let base = DLX_NEXT;
        DLX_NEXT = base + 4;

        let mut k: i64 = 0;
        while k < 4 {
            let n = base + k;
            DLX_R[n as usize] = base + ((k + 1) & 3);
            DLX_L[n as usize] = base + ((k + 3) & 3);
            let col = cols[k as usize];
            let u = DLX_U[col as usize];
            DLX_D[u as usize] = n;
            DLX_U[n as usize] = u;
            DLX_D[n as usize] = col;
            DLX_U[col as usize] = n;
            DLX_COL[n as usize] = col;
            DLX_ROW[n as usize] = row_code;
            DLX_SZ[col as usize] += 1;
            k += 1;
        }
    }
}

fn dlx_cover(c: i64) {
    unsafe {
        let lc = DLX_L[c as usize];
        let rc = DLX_R[c as usize];
        DLX_R[lc as usize] = rc;
        DLX_L[rc as usize] = lc;
        let mut i = DLX_D[c as usize];
        while i != c {
            let mut j = DLX_R[i as usize];
            while j != i {
                let uj = DLX_U[j as usize];
                let dj = DLX_D[j as usize];
                DLX_D[uj as usize] = dj;
                DLX_U[dj as usize] = uj;
                DLX_SZ[DLX_COL[j as usize] as usize] -= 1;
                j = DLX_R[j as usize];
            }
            i = DLX_D[i as usize];
        }
    }
}

fn dlx_uncover(c: i64) {
    unsafe {
        let mut i = DLX_U[c as usize];
        while i != c {
            let mut j = DLX_L[i as usize];
            while j != i {
                DLX_SZ[DLX_COL[j as usize] as usize] += 1;
                let uj = DLX_U[j as usize];
                let dj = DLX_D[j as usize];
                DLX_D[uj as usize] = j;
                DLX_U[dj as usize] = j;
                j = DLX_L[j as usize];
            }
            i = DLX_U[i as usize];
        }
        let lc = DLX_L[c as usize];
        let rc = DLX_R[c as usize];
        DLX_R[lc as usize] = c;
        DLX_L[rc as usize] = c;
    }
}

fn dlx_search(depth: i64) -> i64 {
    unsafe {
        DLX_NODES += 1;

        if DLX_R[0] == 0 {
            let mut k: i64 = 0;
            while k < depth {
                let rc = DLX_ANS[k as usize];
                let r = rc / 81;
                let rem = rc % 81;
                let c = rem / 9;
                let d = rem % 9;
                SOLVED[(r * 9 + c) as usize] = d + 1;
                k += 1;
            }
            return 1;
        }

        let mut best_c = DLX_R[0];
        let mut best_s = DLX_SZ[best_c as usize];
        let mut c = DLX_R[best_c as usize];
        while c != 0 {
            let s = DLX_SZ[c as usize];
            if s < best_s {
                best_s = s;
                best_c = c;
                if s <= 1 { break; }
            }
            c = DLX_R[c as usize];
        }

        if best_s == 0 { return 0; }

        dlx_cover(best_c);
        let mut r = DLX_D[best_c as usize];
        while r != best_c {
            DLX_ANS[depth as usize] = DLX_ROW[r as usize];
            let mut j = DLX_R[r as usize];
            while j != r {
                dlx_cover(DLX_COL[j as usize]);
                j = DLX_R[j as usize];
            }

            if dlx_search(depth + 1) == 1 { return 1; }

            let mut j2 = DLX_L[r as usize];
            while j2 != r {
                dlx_uncover(DLX_COL[j2 as usize]);
                j2 = DLX_L[j2 as usize];
            }
            r = DLX_D[r as usize];
        }

        dlx_uncover(best_c);
        0
    }
}

fn solve_dlx() -> i64 {
    dlx_init();
    let mut row_m: [i64; 9] = [0i64; 9];
    let mut col_m: [i64; 9] = [0i64; 9];
    let mut box_m: [i64; 9] = [0i64; 9];
    unsafe {
        let mut idx: i64 = 0;
        while idx < 81 {
            let v = PUZZLE[idx as usize];
            if v != 0 {
                let r = idx / 9;
                let c = idx % 9;
                let d = v - 1;
                let b = box_of(r, c);
                let bit = 1i64 << d;
                row_m[r as usize] |= bit;
                col_m[c as usize] |= bit;
                box_m[b as usize] |= bit;
                SOLVED[idx as usize] = v;
            }
            idx += 1;
        }
    }

    let mut r: i64 = 0;
    while r < 9 {
        let mut c: i64 = 0;
        while c < 9 {
            if unsafe { PUZZLE[(r * 9 + c) as usize] } == 0 {
                let used = row_m[r as usize] | col_m[c as usize] | box_m[box_of(r, c) as usize];
                let mut d: i64 = 0;
                while d < 9 {
                    if (used & (1i64 << d)) == 0 {
                        dlx_add_row(r, c, d);
                    }
                    d += 1;
                }
            }
            c += 1;
        }
        r += 1;
    }

    unsafe {
        let mut idx: i64 = 0;
        while idx < 81 {
            let v = PUZZLE[idx as usize];
            if v != 0 {
                let r = idx / 9;
                let c = idx % 9;
                let d = v - 1;
                let b = box_of(r, c);
                dlx_cover(1 + r * 9 + c);
                dlx_cover(82 + r * 9 + d);
                dlx_cover(163 + c * 9 + d);
                dlx_cover(244 + b * 9 + d);
            }
            idx += 1;
        }
    }

    dlx_search(0)
}

// ============================================================================
// ENGINE 2: CONSTRAINT PROPAGATION + DIGIT FORCING CHAINS
// ============================================================================
static mut PEERS: [i64; 81 * 20] = [0i64; 81 * 20];
static mut UNITS: [i64; 27 * 9] = [0i64; 27 * 9];
static mut FC_ELIMS: i64 = 0;
static mut FC_CELL_VERITY: i64 = 0;
static mut FC_SINGLES: i64 = 0;
static mut FC_HIDDEN: i64 = 0;

fn init_topology() {
    unsafe {
        let mut u: i64 = 0;
        let mut r: i64 = 0;
        while r < 9 {
            let mut c: i64 = 0;
            while c < 9 {
                UNITS[(u * 9 + c) as usize] = r * 9 + c;
                c += 1;
            }
            u += 1;
            r += 1;
        }
        let mut c2: i64 = 0;
        while c2 < 9 {
            let mut r2: i64 = 0;
            while r2 < 9 {
                UNITS[(u * 9 + r2) as usize] = r2 * 9 + c2;
                r2 += 1;
            }
            u += 1;
            c2 += 1;
        }
        let mut br: i64 = 0;
        while br < 9 {
            let mut bc: i64 = 0;
            while bc < 9 {
                let mut k: i64 = 0;
                let mut dr: i64 = 0;
                while dr < 3 {
                    let mut dc: i64 = 0;
                    while dc < 3 {
                        UNITS[(u * 9 + k) as usize] = (br + dr) * 9 + (bc + dc);
                        k += 1;
                        dc += 1;
                    }
                    dr += 1;
                }
                u += 1;
                bc += 3;
            }
            br += 3;
        }
        let mut idx: i64 = 0;
        while idx < 81 {
            let r3 = idx / 9;
            let c3 = idx % 9;
            let b = box_of(r3, c3);
            let mut p: i64 = 0;
            let mut j: i64 = 0;
            while j < 81 {
                if j != idx {
                    let jr = j / 9;
                    let jc = j % 9;
                    if jr == r3 || jc == c3 || box_of(jr, jc) == b {
                        PEERS[(idx * 20 + p) as usize] = j;
                        p += 1;
                    }
                }
                j += 1;
            }
            idx += 1;
        }
    }
}

fn assign_in(grid: &mut [i64], cell: i64, bit: i64) -> i64 {
    grid[cell as usize] = bit;
    let base = (cell as usize) * 20;
    let mut k: usize = 0;
    while k < 20 {
        let p = unsafe { PEERS[base + k] } as usize;
        let old = grid[p];
        if (old & bit) != 0 {
            let nw = old ^ bit;
            if nw == 0 { return 0; }
            grid[p] = nw;
        }
        k += 1;
    }
    1
}

fn propagate_grid(grid: &mut [i64], track_stats: i64) -> i64 {
    let mut changed: i64 = 1;
    while changed != 0 {
        changed = 0;
        // 1. Naked Singles
        let mut i: usize = 0;
        while i < 81 {
            let m = grid[i];
            if m == 0 { return 0; }
            if (m & (m - 1)) == 0 {
                let base = i * 20;
                let mut k: usize = 0;
                while k < 20 {
                    let p = unsafe { PEERS[base + k] } as usize;
                    let old = grid[p];
                    if (old & m) != 0 {
                        let nw = old ^ m;
                        if nw == 0 { return 0; }
                        grid[p] = nw;
                        changed = 1;
                        if track_stats == 1 && (nw & (nw - 1)) == 0 {
                            unsafe { FC_SINGLES += 1; }
                        }
                    }
                    k += 1;
                }
            }
            i += 1;
        }

        // 2. Hidden Singles across all 27 units
        let mut u: usize = 0;
        while u < 27 {
            let ubase = u * 9;
            let mut d: i64 = 0;
            while d < 9 {
                let bit = 1i64 << d;
                let mut cnt: i64 = 0;
                let mut pos: i64 = -1;
                let mut k: usize = 0;
                while k < 9 {
                    let cell = unsafe { UNITS[ubase + k] } as usize;
                    if (grid[cell] & bit) != 0 {
                        cnt += 1;
                        pos = cell as i64;
                        if cnt > 1 { break; }
                    }
                    k += 1;
                }
                if cnt == 0 { return 0; }
                if cnt == 1 && grid[pos as usize] != bit {
                    if assign_in(grid, pos, bit) == 0 { return 0; }
                    changed = 1;
                    if track_stats == 1 { unsafe { FC_HIDDEN += 1; } }
                }
                d += 1;
            }
            u += 1;
        }
    }
    1
}

fn run_digit_forcing_chains(cand: &mut [i64]) -> i64 {
    let mut union_grid: [i64; 81] = [0i64; 81];
    let mut scratch: [i64; 81] = [0i64; 81];
    let mut progress: i64 = 1;
    while progress != 0 {
        progress = 0;
        if propagate_grid(cand, 1) == 0 { return 0; }
        let mut i: usize = 0;
        while i < 81 {
            let m = cand[i];
            if (m & (m - 1)) != 0 {
                let mut k: usize = 0;
                while k < 81 {
                    union_grid[k] = 0;
                    k += 1;
                }
                let mut valid_branches: i64 = 0;
                let mut eliminated: i64 = 0;
                let mut d: i64 = 0;
                while d < 9 {
                    let bit = 1i64 << d;
                    if (cand[i] & bit) != 0 {
                        let mut q: usize = 0;
                        while q < 81 {
                            scratch[q] = cand[q];
                            q += 1;
                        }
                        let mut ok = assign_in(&mut scratch, i as i64, bit);
                        if ok == 1 { ok = propagate_grid(&mut scratch, 0); }
                        if ok == 0 {
                            cand[i] ^= bit;
                            unsafe { FC_ELIMS += 1; }
                            eliminated = 1;
                            if cand[i] == 0 { return 0; }
                            if propagate_grid(cand, 1) == 0 { return 0; }
                            progress = 1;
                            break;
                        } else {
                            valid_branches += 1;
                            let mut q2: usize = 0;
                            while q2 < 81 {
                                union_grid[q2] |= scratch[q2];
                                q2 += 1;
                            }
                        }
                    }
                    d += 1;
                }
                if eliminated == 0 && valid_branches >= 2 {
                    let mut changed_here: i64 = 0;
                    let mut q3: usize = 0;
                    while q3 < 81 {
                        let common = cand[q3] & union_grid[q3];
                        if common != cand[q3] {
                            cand[q3] = common;
                            unsafe { FC_CELL_VERITY += 1; }
                            changed_here = 1;
                        }
                        q3 += 1;
                    }
                    if changed_here == 1 {
                        if propagate_grid(cand, 1) == 0 { return 0; }
                        progress = 1;
                    }
                }
            }
            i += 1;
        }
    }
    1
}

fn analyze_with_forcing_chains() -> i64 {
    unsafe {
        FC_ELIMS = 0;
        FC_CELL_VERITY = 0;
        FC_SINGLES = 0;
        FC_HIDDEN = 0;
    }
    let mut cand: [i64; 81] = [0i64; 81];
    let mut i: usize = 0;
    while i < 81 {
        cand[i] = 0x1FFi64;
        i += 1;
    }
    i = 0;
    while i < 81 {
        let v = unsafe { PUZZLE[i] };
        if v != 0 {
            let _ = assign_in(&mut cand, i as i64, 1i64 << (v - 1));
        }
        i += 1;
    }
    let _ = run_digit_forcing_chains(&mut cand);
    let mut s: i64 = 0;
    let mut j: usize = 0;
    while j < 81 {
        let m = cand[j];
        if m != 0 && (m & (m - 1)) == 0 { s += 1; }
        j += 1;
    }
    s
}

fn verify_solution() -> i64 {
    let full: i64 = 0x3FE;
    unsafe {
        let mut r: i64 = 0;
        while r < 9 {
            let mut rm: i64 = 0;
            let mut cm: i64 = 0;
            let mut c: i64 = 0;
            while c < 9 {
                rm |= 1i64 << SOLVED[(r * 9 + c) as usize];
                cm |= 1i64 << SOLVED[(c * 9 + r) as usize];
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
                        bm |= 1i64 << SOLVED[((br + dr) * 9 + (bc + dc)) as usize];
                        dc += 1;
                    }
                    dr += 1;
                }
                if bm != full { return 0; }
                bc += 3;
            }
            br += 3;
        }
        let mut i: usize = 0;
        while i < 81 {
            if PUZZLE[i] != 0 && SOLVED[i] != PUZZLE[i] { return 0; }
            i += 1;
        }
    }
    1
}

fn print_board() {
    let mut r: usize = 0;
    while r < 9 {
        let base = r * 9;
        unsafe {
            println!("{} {} {} | {} {} {} | {} {} {}",
                     SOLVED[base], SOLVED[base + 1], SOLVED[base + 2],
                     SOLVED[base + 3], SOLVED[base + 4], SOLVED[base + 5],
                     SOLVED[base + 6], SOLVED[base + 7], SOLVED[base + 8]);
        }
        if r == 2 || r == 5 {
            println!("------+-------+------");
        }
        r += 1;
    }
}

fn report(title: &str) {
    let ok = solve_dlx();
    let fc_cells = analyze_with_forcing_chains();
    println!("=== {} ===", title);
    println!("  DLX solved: {} | valid: {} | DLX search nodes: {}",
             ok, verify_solution(), unsafe { DLX_NODES });
    unsafe {
        println!("  Forcing-Chain logic: cells resolved: {} / 81 | contradiction: {} | verity: {} | singles: {} | hidden: {}",
                 fc_cells, FC_ELIMS, FC_CELL_VERITY, FC_SINGLES, FC_HIDDEN);
    }
}

fn main() {
    init_topology();

    // 1. Arto Inkala's 2012 "World's Hardest Sudoku"
    reset_puzzle();
    set_row(0, 1800000000i64);
    set_row(1, 1003600000i64);
    set_row(2, 1070090200i64);
    set_row(3, 1050007000i64);
    set_row(4, 1000045700i64);
    set_row(5, 1000100030i64);
    set_row(6, 1001000068i64);
    set_row(7, 1008500010i64);
    set_row(8, 1090000400i64);
    report("1. Arto Inkala 2012 (World's Hardest)");
    print_board();

    // 2. Arto Inkala's 2006 "AI Escargot"
    reset_puzzle();
    set_row(0, 1100007090i64);
    set_row(1, 1030020008i64);
    set_row(2, 1009600500i64);
    set_row(3, 1005300900i64);
    set_row(4, 1010080002i64);
    set_row(5, 1600004000i64);
    set_row(6, 1300000010i64);
    set_row(7, 1040000007i64);
    set_row(8, 1007000300i64);
    report("2. AI Escargot (2006)");

    // 3. Easter Monster (21 clues, SE 11.6)
    reset_puzzle();
    set_row(0, 1100000002i64);
    set_row(1, 1090400050i64);
    set_row(2, 1006000700i64);
    set_row(3, 1050903000i64);
    set_row(4, 1000070000i64);
    set_row(5, 1000850040i64);
    set_row(6, 1700000600i64);
    set_row(7, 1030009080i64);
    set_row(8, 1002000001i64);
    report("3. Easter Monster (SE 11.6)");

    // 4. Platinum Blonde (21 clues, notorious backtracking killer)
    reset_puzzle();
    set_row(0, 1000000012i64);
    set_row(1, 1000000003i64);
    set_row(2, 1002300400i64);
    set_row(3, 1001800005i64);
    set_row(4, 1060070800i64);
    set_row(5, 1000009000i64);
    set_row(6, 1008500000i64);
    set_row(7, 1900040500i64);
    set_row(8, 1470006000i64);
    report("4. Platinum Blonde");
}
