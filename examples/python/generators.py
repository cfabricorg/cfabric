def fib_gen(limit):
    a = 0
    b = 1
    for _ in range(limit):
        yield a
        a, b = b, a + b

for v in fib_gen(12):
    print(v)
