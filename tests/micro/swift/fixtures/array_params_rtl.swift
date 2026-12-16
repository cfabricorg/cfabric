func sum(_ a: [Int]) -> Int {
    var i = 0
    var total = 0
    while i < a.count {
        total = total + a[i]
        i = i + 1
    }
    return total
}
func bumped(_ a: [Int]) -> Int {
    var b = a
    b[0] = 99
    return b[0]
}
func doubled(_ n: Int) -> [Int] {
    return [n, n * 2, n * 3]
}
func identity(_ a: [Int]) -> [Int] {
    return a
}
var a = [1, 2, 3]
var r = doubled(4)
var q = identity([9, 8])
print(sum(a) * 1000 + sum(r) * 10 + r.count + bumped(a) - a[0] + q.count + q[1])
