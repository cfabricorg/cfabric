struct Point {
    var x: Int
    var y: Int
}
func make(_ x: Int, _ y: Int) -> Point {
    return Point(x: x, y: y)
}
func addp(_ a: Point, _ b: Point) -> Point {
    return Point(x: a.x + b.x, y: a.y + b.y)
}
let a = make(3, 4)
let b = addp(a, make(10, 20))
print(b.x + b.y + a.x + a.y)
