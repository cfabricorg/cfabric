func build(_ a: inout [Int], _ n: Int) {
    a.removeAll()
    var i = 0
    while i < n {
        a.append(i * i)
        i = i + 1
    }
}
func local(_ a: [Int]) -> Int {
    var b = a
    b.append(99)
    return b.count * 10 + (b.last ?? 0)
}
func sum(_ a: [Int]) -> Int {
    var s = 0
    for x in a {
        s = s + x
    }
    return s
}
var a = [7, 7, 7, 7]
build(&a, 5)
print(a.count * 1000 + sum(a))
print(a.last ?? -1)
print(a.first ?? -1)
print(a.contains(9))
var x = [1, 2]
print(local(x))
print(x.count)
var q = [4, 5, 6]
q.insert(0, at: q.count)
print(q.count * 100 + (q.last ?? 0))
var j = 0
var found = 0
while j < 3 {
    if q.contains(j * 2) {
        found = found * 10 + 1
    } else {
        found = found * 10 + 2
    }
    j = j + 1
}
print(found)
