struct Point { var x: Int; var y: Int }
func maybe(_ n: Int) -> Point? {
    if n < 0 { return nil }
    return Point(x: n, y: n * 2)
}
func total(_ n: Int) -> Int {
    if let p = maybe(n) { return p.x + p.y }
    return -1
}
let a: Point? = maybe(4)
let b: Point? = nil
let c: Point = a ?? Point(x: 1, y: 2)
let d: Point = b ?? Point(x: 3, y: 4)
var extra = 0
if a != nil { extra = extra + 1 }
if b == nil { extra = extra + 1 }
print(total(4) + total(-1) + c.x + c.y + d.x + d.y + extra)
