func bump(_ a: inout [Int]) {
    var i = 0
    while i < a.count {
        a[i] = a[i] + i * 10
        i = i + 1
    }
}
func twice(_ a: inout [Int]) {
    bump(&a)
    bump(&a)
}
func total(_ a: [Int]) -> Int {
    var s = 0
    for x in a {
        s = s + x
    }
    return s
}
var a = [1, 2, 3]
twice(&a)
var b = [5, 6]
bump(&b)
print(total(a) * 100 + total(b))
