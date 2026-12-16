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
protocol Echo {
    func echo<T>(_ x: T) -> T
    func add<T: Valuable>(_ x: T, _ n: Int) -> Int
}
struct S: Echo {
    var base: Int
    func echo<T>(_ x: T) -> T { return x }
    func add<T: Valuable>(_ x: T, _ n: Int) -> Int { return self.base + x.value() + n }
}
class C: Echo {
    var base: Int
    init(_ b: Int) { self.base = b }
    func echo<T>(_ x: T) -> T { return x }
    func add<T: Valuable>(_ x: T, _ n: Int) -> Int { return self.base * x.value() + n }
}
protocol Defaulted {
    func ident<T>(_ x: T) -> T
    func base() -> Int
}
extension Defaulted {
    func ident<T>(_ x: T) -> T {
        let k = self.base()
        return x
    }
}
struct D: Defaulted {
    var b: Int
    func base() -> Int { return self.b }
}
var ep: Echo = S(base: 4)
let e1 = ep.echo(7)
let e2 = ep.add(V1(v: 5), 2)
ep = C(3)
let e3 = ep.echo(9)
let e4 = ep.add(V2(v: 5), 1)
let dp: Defaulted = D(b: 2)
let d1 = dp.ident(11)
let d2 = dp.ident("ok")
print(e1)
print(e2)
print(e3)
print(e4)
print(d1)
print(d2)
