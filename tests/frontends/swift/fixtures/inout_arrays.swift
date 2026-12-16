func bump(_ a: inout [Int]) {
    var i = 0
    while i < a.count {
        a[i] = a[i] * 2
        i = i + 1
    }
}
func addOne(_ a: inout [Int]) {
    bump(&a)
    for i in 0..<a.count {
        a[i] = a[i] + 1
    }
}
func total(_ a: [Int]) -> Int {
    var s = 0
    for x in a {
        s = s + x
    }
    return s
}
func peek(_ a: inout [Int]) -> Int {
    var b = a
    b[0] = 1000
    return b[0] - a[0]
}
var a = [1, 2, 3]
var b = [10, 20]
addOne(&a)
addOne(&b)
print(a[0] * 100 + a[1] * 10 + a[2])
print(b[0] * 100 + b[1] * 10 + b.count)
print(total(a) + total(b))
print(peek(&a))
print(a[0])
var sliceSum = 0
for x in a[1..<3] {
    sliceSum = sliceSum + x
}
print(sliceSum)
