@hw
def sum_sq(n: int) -> int:
    acc = 0
    for i in range(1, n + 1):
        acc += i * i
    return acc

def main() -> int:
    print(sum_sq(10))
    return 0
