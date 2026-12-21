def collatz_len(n):
    steps = 0
    while n > 1:
        if n % 2 == 0:
            n = n // 2
        else:
            n = 3 * n + 1
        steps += 1
    return steps

def run():
    best = 0
    for i in range(1, 50001):
        c = collatz_len(i)
        if c > best:
            best = c
    return best

if __name__ == "__main__":
    print(run())
