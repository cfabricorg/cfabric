import math

def run():
    acc = 0.0
    for i in range(1, 1000001):
        x = i * 0.001
        acc = acc + math.sin(x) + math.cos(x)
    return int(acc * 1000.0)

if __name__ == "__main__":
    print(run())
