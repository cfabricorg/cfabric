func idf<T>(_ x: T) -> T { return x }
struct Point { var x: Int; var y: Int }
struct Box {
    var v: Int
    func pick<T>(_ x: T, _ y: T) -> T {
        if self.v > 0 { return x }
        return y
    }
    func id<T>(_ x: T) -> T { return idf(x) }
    func countDown<T>(_ x: T, _ n: Int) -> T {
        if n <= 0 { return x }
        return self.countDown(x, n - 1)
    }
    mutating func bump<T>(_ x: T, _ n: Int) -> T {
        self.v = self.v + n
        return x
    }
    mutating func makePoint(_ n: Int) -> Point {
        self.v = self.v + n
        return Point(x: self.v, y: n)
    }
}
enum Light {
    case off
    case on
    func choose<T>(_ a: T, _ b: T) -> T {
        switch self {
        case .off: return a
        case .on: return b
        }
    }
    mutating func flip<T>(_ x: T) -> T {
        switch self {
        case .off: self = .on
        case .on: self = .off
        }
        return x
    }
}
class C {
    var x: Int
    init(_ x: Int) { self.x = x }
    func second<T, U>(_ a: T, _ b: U) -> U { return b }
    func pick<T>(_ x: T, _ y: T) -> T {
        if self.x > 0 { return x }
        return y
    }
    func countDown<T>(_ x: T, _ n: Int) -> T {
        if n <= 0 { return x }
        return self.countDown(x, n - 1)
    }
}
var b = Box(v: 2)
print(b.pick(10, 20))
print(b.id(7))
print(b.countDown(true, 3))
print(b.bump(99, 3))
print(b.v)
let p = b.makePoint(4)
print(p.x)
print(p.y)
print(b.v)
var l = Light.on
print(l.choose(1, 2))
print(l.choose(false, true))
print(l.flip(42))
print(l.choose(1, 2))
let c = C(5)
print(c.second(1, Point(x: 3, y: 4)).y)
print(c.pick(5, 6))
print(c.countDown(8, 2))
let c2 = C(0)
print(c2.pick(5, 6))
