func even(_ n: Int) -> Int {
    if n < 1 { return 1 }
    return odd(n - 1)
}
func odd(_ n: Int) -> Int {
    if n < 1 { return 0 }
    return even(n - 1)
}
print(even(10) * 10 + odd(9) + even(7))
