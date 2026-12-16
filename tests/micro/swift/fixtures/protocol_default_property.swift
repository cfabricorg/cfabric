protocol P {
    var v: Int { get }
    func bump() -> Int
}
extension P {
    func bump() -> Int { return self.v + 1 }
}
struct S: P {
    var v: Int
}
class C: P {
    var v: Int
    init(_ v: Int) { self.v = v }
}
let s: P = S(v: 4)
print(s.bump())
let c: P = C(9)
print(c.bump())
