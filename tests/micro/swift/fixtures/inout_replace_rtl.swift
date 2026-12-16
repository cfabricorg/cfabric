struct Pair {
    var a: Int
    var b: Int
}
func reset(_ a: inout [Int]) {
    a = [7, 8, 9]
}
func grow(_ a: inout [Int], _ n: Int) {
    a = [n, n + 1, n + 2, n + 3]
}
func split(_ a: inout [Int], _ n: Int) -> Pair {
    a = [n, n + 1]
    return Pair(a: a.count, b: n)
}
func total(_ a: [Int]) -> Int {
    var s = 0
    for x in a {
        s = s + x
    }
    return s
}
var a = [1, 2, 3]
reset(&a)
var t = total(a) * 10 + a.count
grow(&a, 5)
var p = split(&a, 2)
print(t * 10000 + total(a) * 100 + a.count * 10 + p.a * 2 + p.b)
