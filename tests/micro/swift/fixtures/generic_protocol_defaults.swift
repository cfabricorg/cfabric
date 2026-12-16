protocol Valuable {
    func value() -> Int
}
struct V1: Valuable {
    var v: Int
    func value() -> Int { return self.v }
}
struct V2: Valuable {
    var v: Int
    func value() -> Int { return self.v * 2 }
}
protocol Accumulator {
    mutating func add<T: Valuable>(_ x: T) -> Int
}
struct Acc: Accumulator {
    var total: Int
    mutating func add<T: Valuable>(_ x: T) -> Int {
        self.total = self.total + x.value()
        return self.total
    }
}
protocol DefaultEq {
    func pick<A, B>(_ a: A, _ b: B) -> A where B == A
    func mark(_ n: Int) -> Int
}
extension DefaultEq {
    func pick<A, B>(_ a: A, _ b: B) -> A where B == A {
        let k = self.mark(3)
        return a
    }
}
struct M: DefaultEq {
    func mark(_ n: Int) -> Int { return n + 1 }
}
var acc = Acc(total: 10)
var ap: Accumulator = acc
print(ap.add(V1(v: 4)))
print(ap.add(V2(v: 5)))
let m = M()
let mp: DefaultEq = m
print(mp.pick(8, 9))
print(mp.pick("aa", "bb"))
print(m.pick(12, 13))
