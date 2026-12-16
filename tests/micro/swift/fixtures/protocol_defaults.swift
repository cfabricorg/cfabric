protocol P {
    func base() -> Int
    func add(_ x: Int) -> Int
    func twice() -> Int
}
extension P {
    func add(_ x: Int) -> Int {
        return self.base() + x
    }
    func twice() -> Int {
        return self.add(0) * 2
    }
}
struct S: P {
    var v: Int
    func base() -> Int { return self.v }
}
enum E: P {
    case low
    case high
    func base() -> Int {
        switch self {
        case .low: return 1
        case .high: return 10
        }
    }
}
class C: P {
    var v: Int
    init(_ v: Int) { self.v = v }
    func base() -> Int { return self.v + 100 }
}
let s = S(v: 5)
print(s.add(3))
print(s.twice())
let e: P = E.high
print(e.add(4))
print(e.twice())
let c: P = C(7)
print(c.add(1))
print(c.twice())
print(E.high.twice())
print(C(9).twice())
