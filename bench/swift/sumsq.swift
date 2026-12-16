func sumsq(_ n: Int) -> Int {
    if n < 1 { return 0 }
    return n * n + sumsq(n - 1)
}
print(sumsq(1000))
