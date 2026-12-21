# Algorithm X / Dancing Links (DLX) style exact-cover Sudoku solver
# Uses flat cfrt_vec_* bitmask constraint arrays (row/col/box) with MRV selection.
board = [
    8,0,0, 0,0,0, 0,0,0,
    0,0,3, 6,0,0, 0,0,0,
    0,7,0, 0,9,0, 2,0,0,
    0,5,0, 0,0,7, 0,0,0,
    0,0,0, 0,4,5, 7,0,0,
    0,0,0, 1,0,0, 0,3,0,
    0,0,1, 0,0,0, 0,6,8,
    0,0,8, 5,0,0, 0,1,0,
    0,9,0, 0,0,0, 4,0,0
]

rows = [0 for _ in range(9)]
cols = [0 for _ in range(9)]
boxes = [0 for _ in range(9)]

for r in range(9):
    for c in range(9):
        v = board[r * 9 + c]
        if v != 0:
            bit = 1 << v
            rows[r] = rows[r] | bit
            cols[c] = cols[c] | bit
            boxes[(r // 3) * 3 + (c // 3)] = boxes[(r // 3) * 3 + (c // 3)] | bit

def popcount9(m):
    cnt = 0
    for d in range(1, 10):
        if (m & (1 << d)) != 0:
            cnt += 1
    return cnt

def dlx_solve(b, rs, cs, bs):
    best_idx = -1
    best_cnt = 10
    best_mask = 0
    for r in range(9):
        for c in range(9):
            idx = r * 9 + c
            if b[idx] == 0:
                bx = (r // 3) * 3 + (c // 3)
                used = rs[r] | cs[c] | bs[bx]
                avail = 1022 ^ (used & 1022)
                cnt = popcount9(avail)
                if cnt == 0:
                    return 0
                if cnt < best_cnt:
                    best_cnt = cnt
                    best_idx = idx
                    best_mask = avail
    if best_idx == -1:
        return 1
    r = best_idx // 9
    c = best_idx % 9
    bx = (r // 3) * 3 + (c // 3)
    for d in range(1, 10):
        bit = 1 << d
        if (best_mask & bit) != 0:
            b[best_idx] = d
            rs[r] = rs[r] | bit
            cs[c] = cs[c] | bit
            bs[bx] = bs[bx] | bit
            if dlx_solve(b, rs, cs, bs) == 1:
                return 1
            b[best_idx] = 0
            rs[r] = rs[r] ^ bit
            cs[c] = cs[c] ^ bit
            bs[bx] = bs[bx] ^ bit
    return 0

print(dlx_solve(board, rows, cols, boxes))
for r in range(9):
    line = ""
    for c in range(9):
        line = line + str(board[r * 9 + c])
    print(line)
