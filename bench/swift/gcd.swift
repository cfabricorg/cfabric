func gcd(_ a: Int, _ b: Int) -> Int { return b < 1 ? a : gcd(b, a % b) }
func sumgcd(_ i: Int, _ acc: Int) -> Int { return i < 1 ? acc : sumgcd(i - 1, acc + gcd(i, 123456)) }
print(sumgcd(4000, 0))
