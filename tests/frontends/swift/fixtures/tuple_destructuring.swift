func pair(_ x: Int, _ y: Int) -> (Int, Int) { return (x + y, x - y) }
let (a, b): (Int, Int) = pair(10, 3)
var (c, _) = pair(a, b)
let ((d, e), f) = ((1, 2), 3)
print(a + b + c + d * 100 + e * 10 + f)
