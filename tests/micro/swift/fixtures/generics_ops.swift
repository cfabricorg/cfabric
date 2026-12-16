func id<T>(_ x: T) -> T { return x }
func twice<T>(_ x: T) -> T { return x + x }
func quad<T>(_ x: T) -> T { return twice(twice(x)) }
func repeatTwice<T>(_ x: T, _ n: Int) -> T {
    if n <= 0 { return x }
    return repeatTwice(x + x, n - 1)
}
struct Point { var x: Int; var y: Int }
func idp<T>(_ p: T) -> T { return p }
var s = "abc"
var kept = id(s)
s = "xyz"
print(kept)
print(quad(4))
let p = idp(Point(x: 3, y: 4))
print(p.x + p.y)
print(twice(21))
print(twice("ab"))
print(repeatTwice(3, 2))
print(repeatTwice("x", 2))
