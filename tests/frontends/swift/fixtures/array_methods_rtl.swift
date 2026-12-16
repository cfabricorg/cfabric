func squares(_ a: inout [Int], _ n: Int) {
    a.removeAll()
    var i = 0
    while i < n {
        a.append(i * 2)
        i = i + 1
    }
}
func total(_ a: [Int]) -> Int {
    var s = 0
    for x in a {
        s = s + x
    }
    return s
}
var a = [9, 9, 9, 9, 9, 9]
squares(&a, 6)
var t = total(a) * 10 + a.count
var gone = a.remove(at: 1) + a.removeLast()
a.insert(7, at: 1)
a.insert(8, at: 0)
var bonus = 0
if a.contains(7) {
    bonus = 1
}
print(t * 1000 + total(a) + a.count * 10 + gone + (a.first ?? 0) + bonus)
