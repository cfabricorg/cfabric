func total(_ a: [Int]) -> Int {
    var s = 0
    for x in a {
        s = s + x
    }
    return s
}
var a = [1, 2, 3, 4, 5]
var r = 1..<4
var s = 0
for i in r {
    s = s + a[i]
}
print(s)
var b = a[1..<4]
print(b.count)
var bs = 0
for x in b {
    bs = bs + x
}
print(bs)
var c = a[2...4]
print(c.count)
var cs = 0
for x in c {
    cs = cs + x
}
print(cs)
print(total(a))
var lo = 1
var hi = 4
var d = a[lo..<hi]
print(d.count)
var t = 0
for i in 1...3 {
    t = t + i
}
print(t)
