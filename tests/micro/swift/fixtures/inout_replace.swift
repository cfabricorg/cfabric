func reset(_ a: inout [Int]) {
    a = [7, 8, 9]
}
func shrink(_ a: inout [Int]) {
    a = [1]
}
func grow(_ a: inout [Int], _ n: Int) {
    a = [n, n + 1, n + 2, n + 3]
}
func copyFrom(_ dst: inout [Int], _ src: [Int]) {
    dst = src
}
func fill(_ a: inout [Int], _ n: Int) -> Int {
    a = [n, n * 2, n * 3]
    return a.count * 100 + a[2]
}
func outer(_ a: inout [Int]) {
    grow(&a, 4)
    shrink(&a)
}
func maybe(_ a: inout [Int], _ n: Int) -> Int {
    if n < 0 {
        a = [1, 2]
        return 1
    }
    a = [3, 4, 5]
    return 2
}
struct Pair {
    var a: Int
    var b: Int
}
func pair(_ a: inout [Int], _ n: Int) -> Pair {
    a = [n, n + 1]
    return Pair(a: a.count, b: n * 10)
}
func two(_ x: inout [Int], _ y: inout [Int]) {
    x = [1, 2, 3, 4]
    y = [9]
}
var a = [1, 2, 3]
reset(&a)
print(a.count)
print(a[0] * 100 + a[1] * 10 + a[2])
shrink(&a)
print(a.count)
print(a[0])
grow(&a, 5)
print(a.count)
print(a[3])
copyFrom(&a, [9, 9])
print(a.count)
print(a[0] + a[1])
print(fill(&a, 2))
print(a.count)
print(a[1])
outer(&a)
print(a.count)
print(a[0])
print(maybe(&a, -1))
print(a.count * 10 + a[1])
print(maybe(&a, 0))
print(a.count * 10 + a[2])
var p = pair(&a, 6)
print(p.a * 10 + p.b)
print(a.count)
var x = [0, 0]
var y = [0]
two(&x, &y)
print(x.count * 100 + y.count * 10 + x[3])
