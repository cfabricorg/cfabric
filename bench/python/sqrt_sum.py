import math

def run():
    acc = 0.0
    for i in range(1, 5000001):
        acc = acc + math.sqrt(i)
    return int(acc)

if __name__ == "__main__":
    print(run())
