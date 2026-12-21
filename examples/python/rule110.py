# Rule 110 cellular automaton (port of examples/c/rule110.c)
n = 48
row = [0 for _ in range(n)]
nxt = [0 for _ in range(n)]
row[n - 2] = 1

for _ in range(24):
    line = ""
    for i in range(n):
        if row[i] == 1:
            line = line + "#"
        else:
            line = line + " "
    print(line)
    for i in range(1, n - 1):
        pat = (row[i - 1] << 2) | (row[i] << 1) | row[i + 1]
        if pat == 7 or pat == 4 or pat == 0:
            nxt[i] = 0
        else:
            nxt[i] = 1
    for i in range(n):
        row[i] = nxt[i]
