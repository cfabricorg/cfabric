func pair(_ x: Int, _ y: Int) -> (Int, Int) { return (x + y, x - y) }
var a = 0
var b = 0
(a, b) = pair(10, 3)
let (c, d) = pair(a, b)
(a, b) = (b, a)
var x = 0
var y = 0
((x, y), _) = ((4, 5), 6)
print(a * 1000 + b * 100 + c * 10 + d + x + y)
