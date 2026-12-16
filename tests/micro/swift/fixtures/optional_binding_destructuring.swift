func pairOpt(_ n: Int) -> (Int, Int)? {
    if n < 0 { return nil }
    return (n, n + 1)
}
func sumPair(_ n: Int) -> Int {
    if let (a, b): (Int, Int) = pairOpt(n) {
        return a + b
    }
    return -1
}
func deep(_ n: Int) -> ((Int, Int), Int)? {
    if n < 0 { return nil }
    return ((n, n + 1), n + 2)
}
func deepSum(_ n: Int) -> Int {
    if var ((a, b), c) = deep(n) {
        a = a + 1
        return a + b + c
    }
    return -1
}
print(sumPair(3) + sumPair(-2))
print(deepSum(4) + deepSum(-1))
