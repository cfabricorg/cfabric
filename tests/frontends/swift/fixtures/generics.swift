func identity<T>(_ x: T) -> T { return x }
func choose<T>(_ c: Bool, _ a: T, _ b: T) -> T {
    if c { return a }
    return b
}
func show<T>(_ x: T) -> T {
    print(x)
    return x
}
func second<T, U>(_ a: T, _ b: U) -> U { return b }
func countDown<T>(_ x: T, _ n: Int) -> T {
    if n <= 0 { return x }
    return countDown(x, n - 1)
}
func wrap<T>(_ x: T, _ label: String) -> T {
    if label.isEmpty { return x }
    return x
}
func head<T>(_ x: T) -> T {
    let a: [T] = [x]
    return a[0]
}
func mark<T>(_ x: T) -> T {
    var y: T = x
    y = x
    return y
}
struct Point { var x: Int; var y: Int }
func idp<T>(_ p: T) -> T { return p }
var s = "abc"
var kept = identity(s)
s = "xyz"
print(kept)
var pa = [1, 2]
var pb = pa
print(identity(pb).count)
let p = idp(Point(x: 3, y: 4))
print(p.x + p.y)
print(identity(42))
print(identity("abc"))
print(choose(true, 7, 9))
print(choose(false, true, false))
print(show(5))
print(show("hi"))
print(second(1, "two"))
print(countDown(11, 3))
print(wrap("keep", "label"))
print(wrap("keep", ""))
print(head(41))
print(mark(13))
