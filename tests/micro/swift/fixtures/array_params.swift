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
func addFirst(_ a: [Int], _ b: Int) -> Int {
    return a[0] + b
}
func zip(_ a: [Int], _ b: [Int]) -> Int {
    var i = 0
    var total = 0
    while i < a.count {
        total = total + a[i] * b[i]
        i = i + 1
    }
    return total
}
func identity(_ a: [Int]) -> [Int] {
    return a
}
var a = [1, 2, 3]
print(sum(a))
print(sum([4, 5, 6, 7]))
print(bumped(a))
print(a[0])
var r = doubled(4)
print(r.count)
print(r[0] + r[2])
print(addFirst(doubled(2), 10))
print(zip(a, [4, 5, 6]))
print(zip([7, 8], [9, 10]))
var q = identity([9, 8])
print(q.count + q[1])
