func total(_ a: [Int]) -> Int {
    var s = 0
    for x in a {
        s = s + x
    }
    return s
}
var a = [1, 2, 3, 4, 5]
var s = 0
for i in 0..<a.count {
    s = s + a[i]
}
var b = a[1..<4]
var bs = 0
for x in b {
    bs = bs + x
}
print(s * 1000 + bs * 10 + b.count + total(a))
