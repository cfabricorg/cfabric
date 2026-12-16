struct Point { var x: Int; var y: Int }
enum Color { case red, green, blue }
func code(_ c: Color) -> Int {
    switch c {
    case .red: return 1
    case .green: return 2
    default: return 3
    }
}
func maybe(_ n: Int) -> Point? {
    if n < 0 { return nil }
    return Point(x: n, y: n * 2)
}
var p = Point(x: 3, y: 4)
let q = p
p.x = 10
let a: Point? = maybe(4)
let b: Point = a ?? Point(x: 1, y: 2)
var nums = [3, 1, 2, 4, 5]
nums[1] = 9
var s = "cf"
s = s + "abric"
if s.hasPrefix("cf") { s = s.uppercased() }
print(p.x + q.x + q.y + code(.green) + b.x + b.y)
print(nums[0] + nums[1] + nums[4])
print(s)
print(s.count)
