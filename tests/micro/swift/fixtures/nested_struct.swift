struct Point { var x: Int; var y: Int }
struct Rect { var a: Point; var b: Point }
func area(_ r: Rect) -> Int {
    return (r.b.x - r.a.x) * (r.b.y - r.a.y)
}
var r = Rect(a: Point(x: 1, y: 2), b: Point(x: 5, y: 7))
let p = r.a
r.a.x = 10
print(area(r) + p.x + r.a.y + r.b.x)
