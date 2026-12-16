func maybe(_ n: Int) -> Int? {
    if n < 0 { return nil }
    return n
}
func noisy(_ n: Int) -> Int {
    print(n)
    return n
}
func pairOpt(_ n: Int) -> (Int, Int)? {
    if n < 0 { return nil }
    return (n, n + 1)
}
func score(_ a: Int, _ b: Int) -> Int {
    if let x = maybe(a), let y = maybe(noisy(b)), x > 0, y > 0 {
        return x + y
    } else {
        return -1
    }
}
func pairScore(_ n: Int) -> Int {
    if let (a, b) = pairOpt(n), a > 0 {
        return a * 10 + b
    }
    return -1
}
print(score(2, 3))
print(score(-1, 9))
print(pairScore(4))
print(pairScore(-2))
var i = 5
var s = 0
while let v = maybe(i), v > 2 {
    s = s + v
    i = i - 1
}
print(s)
var flag = 0
if true, 2 > 1, 1 < 2 {
    flag = 7
}
print(flag)
