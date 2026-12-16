struct Point {
    var x: Int
    var y: Int
}
func sum(_ p: Point) -> Int {
    return p.x + p.y
}
var p = Point(x: 3, y: 4)
let q = p
p.x = 10
print(sum(p) + sum(q) + p.x + q.y)
