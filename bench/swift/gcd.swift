func gcd(_ a: Int, _ b: Int) -> Int {
    if b < 1 { return a }
    return gcd(b, a % b)
}
func sumgcd(_ i: Int, _ acc: Int) -> Int {
    if i < 1 { return acc }
    return sumgcd(i - 1, acc + gcd(i, 123456))
}
print(sumgcd(4000, 0))
