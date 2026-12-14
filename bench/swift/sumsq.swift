func sumsq(_ n: Int) -> Int { return n < 1 ? 0 : n * n + sumsq(n - 1) }
print(sumsq(1000))
