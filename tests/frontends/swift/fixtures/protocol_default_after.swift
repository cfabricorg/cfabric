protocol P {
    func base() -> Int
    func twice() -> Int
}
struct S: P {
    var v: Int
    func base() -> Int { return self.v }
}
extension P {
    func twice() -> Int { return self.base() * 2 }
}
let s: P = S(v: 6)
print(s.twice())
