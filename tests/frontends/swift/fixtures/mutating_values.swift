struct Point { var x: Int; var y: Int }
struct Counter {
    var value: Int
    var p: Point
    mutating func add(_ n: Int) -> Int {
        self.value = self.value + n
        self.p.x = self.p.x + n
        return self.value + self.p.x
    }
    mutating func replace(_ v: Int) -> Point {
        self.value = v
        return Point(x: self.value, y: self.p.y)
    }
}
enum Light {
    case off
    case on
    mutating func toggle() -> Int {
        switch self {
        case .off: self = .on; return 1
        case .on: self = .off; return 0
        }
    }
    func value() -> Int {
        switch self {
        case .off: return 0
        case .on: return 1
        }
    }
}
var c = Counter(value: 3, p: Point(x: 1, y: 2))
print(c.add(4))
print(c.add(2))
var d = c
print(d.add(1))
print(c.value)
let q = c.replace(10)
print(q.x + q.y)
print(c.value)
var l = Light.off
print(l.toggle())
print(l.value())
print(l.toggle())
print(l.value())
