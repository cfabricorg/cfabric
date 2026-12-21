def is_prime(n):
    if n < 2:
        return 0
    if n == 2:
        return 1
    if n % 2 == 0:
        return 0
    d = 3
    while d * d <= n:
        if n % d == 0:
            return 0
        d += 2
    return 1

def run():
    count = 0
    for n in range(2, 50001):
        count += is_prime(n)
    return count

if __name__ == "__main__":
    print(run())
