def gcd(a, b):
    while b != 0:
        t = a % b
        a = b
        b = t
    return a

def run():
    acc = 0
    for i in range(1, 1001):
        for j in range(1, 1001):
            acc += gcd(i, j)
    return acc

if __name__ == "__main__":
    print(run())
