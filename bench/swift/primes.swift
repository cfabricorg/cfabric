func isprime(_ n: Int, _ d: Int) -> Int {
    if n < 2 { return 0 }
    if n < d * d { return 1 }
    if n % d < 1 { return 0 }
    return isprime(n, d + 1)
}
func nextprime(_ n: Int) -> Int {
    if isprime(n, 2) == 1 { return n }
    return nextprime(n + 1)
}
func sumprimes(_ count: Int, _ cand: Int, _ acc: Int) -> Int {
    if count < 1 { return acc }
    let p = nextprime(cand)
    return sumprimes(count - 1, p + 1, acc + p)
}
print(sumprimes(100, 2, 0))
