def run():
    acc = 0.0
    sign = 1.0
    for i in range(5000000):
        acc = acc + sign / (2.0 * i + 1.0)
        sign = -sign
    return int(acc * 4.0 * 1000000.0)

if __name__ == "__main__":
    print(run())
