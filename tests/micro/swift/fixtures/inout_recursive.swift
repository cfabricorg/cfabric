func fill(_ a: inout [Int], _ i: Int, _ n: Int) {
    if i >= n {
        return
    }
    a[i] = i * 10
    fill(&a, i + 1, n)
}
func total(_ a: [Int]) -> Int {
    var s = 0
    for x in a {
        s = s + x
    }
    return s
}
var a = [0, 0, 0, 0, 0]
fill(&a, 0, 5)
print(total(a) + a.count)
