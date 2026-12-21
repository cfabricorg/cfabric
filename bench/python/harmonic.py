def run():
    acc = 0.0
    for i in range(1, 5000001):
        acc = acc + 1.0 / i
    return int(acc * 1000000.0)

if __name__ == "__main__":
    print(run())
