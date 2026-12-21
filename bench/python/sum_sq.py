def run():
    acc = 0
    for i in range(1, 500001):
        acc += i * i
    return acc

if __name__ == "__main__":
    print(run())
