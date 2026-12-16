func bump(_ n: Int) -> Int { return n + 1 }
func f(_ n: Int) -> Int {
    if n < 1 { return 1 }
    let x = n * 2
    let y = g(n - 1)
    return bump(x + y)
}
func g(_ n: Int) -> Int {
    if n < 1 { return 3 }
    let z = n
    return z + f(n - 1)
}
print(f(4))
