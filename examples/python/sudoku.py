# Recursive backtracking Sudoku solver (port of examples/c/sudoku.c)
board = [
    5,3,0, 0,7,0, 0,0,0,
    6,0,0, 1,9,5, 0,0,0,
    0,9,8, 0,0,0, 0,6,0,
    8,0,0, 0,6,0, 0,0,3,
    4,0,0, 8,0,3, 0,0,1,
    7,0,0, 0,2,0, 0,0,6,
    0,6,0, 0,0,0, 2,8,0,
    0,0,0, 4,1,9, 0,0,5,
    0,0,0, 0,8,0, 0,7,9
]

def valid(b, r, c, v):
    for i in range(9):
        if b[r * 9 + i] == v or b[i * 9 + c] == v:
            return 0
    br = (r // 3) * 3
    bc = (c // 3) * 3
    for dr in range(3):
        for dc in range(3):
            if b[(br + dr) * 9 + (bc + dc)] == v:
                return 0
    return 1

def solve(b):
    for idx in range(81):
        if b[idx] == 0:
            r = idx // 9
            c = idx % 9
            for v in range(1, 10):
                if valid(b, r, c, v) == 1:
                    b[idx] = v
                    if solve(b) == 1:
                        return 1
                    b[idx] = 0
            return 0
    return 1

ok = solve(board)
print(ok)
for r in range(9):
    line = ""
    for c in range(9):
        line = line + str(board[r * 9 + c])
    print(line)
