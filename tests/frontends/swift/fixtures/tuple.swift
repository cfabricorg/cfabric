func pair(_ x: Int, _ y: Int) -> (Int, Int) {
    return (x + y, x - y)
}
let p: (Int, Int) = pair(10, 3)
var q = p
q.0 = 99
print(p.0 + p.1 + q.0 + q.1)
