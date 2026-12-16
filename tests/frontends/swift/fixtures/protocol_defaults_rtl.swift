protocol P {
    func area() -> Int
    func describe() -> Int
}
extension P {
    func describe() -> Int {
        return self.area() * 10
    }
}
struct S: P {
    var v: Int
    func area() -> Int { return self.v }
}
enum E: P {
    case low
    case high
    func area() -> Int {
        switch self {
        case .low: return 2
        case .high: return 3
        }
    }
}
class C: P {
    var v: Int
    init(_ v: Int) { self.v = v }
    func area() -> Int { return self.v * 2 }
}
let s: P = S(v: 4)
let e: P = E.high
let c: P = C(5)
print(s.describe() * 1000 + e.describe() * 100 + c.describe())
