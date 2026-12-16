protocol Echo {
    func echo<T>(_ x: T) -> T
    func label<T>(_ x: T, _ n: Int) -> String
}
struct S: Echo {
    var base: Int
    func echo<T>(_ x: T) -> T { return x }
    func label<T>(_ x: T, _ n: Int) -> String { return "S" + String(n + self.base) }
}
class C: Echo {
    var base: Int
    init(_ b: Int) { self.base = b }
    func echo<T>(_ x: T) -> T { return x }
    func label<T>(_ x: T, _ n: Int) -> String { return "C" + String(n * self.base) }
}
enum E: Echo {
    case small
    case big
    func echo<T>(_ x: T) -> T { return x }
    func label<T>(_ x: T, _ n: Int) -> String {
        switch self {
        case .small: return "e" + String(n)
        case .big: return "E" + String(n)
        }
    }
}
protocol Named {
    func name() -> String
}
struct Dog: Named {
    var n: String
    func name() -> String { return self.n }
}
struct Cat: Named {
    var n: String
    func name() -> String { return self.n + "!" }
}
protocol Joiner {
    func describe<T: Named>(_ x: T, _ k: Int) -> String
    func join<T>(_ a: T, _ b: T) -> String where T: Named
}
struct J: Joiner {
    func describe<T: Named>(_ x: T, _ k: Int) -> String {
        return x.name() + String(k)
    }
    func join<T: Named>(_ a: T, _ b: T) -> String {
        return a.name() + b.name()
    }
}
protocol Defaulted {
    func ident<T>(_ x: T) -> T
    func base() -> Int
}
extension Defaulted {
    func ident<T>(_ x: T) -> T {
        let n = self.base()
        return x
    }
}
struct D1: Defaulted {
    func base() -> Int { return 3 }
}
class D2: Defaulted {
    var b: Int
    init(_ b: Int) { self.b = b }
    func base() -> Int { return self.b }
}
var s = S(base: 4)
let c = C(3)
var e = E.big
var ep: Echo = s
print(ep.echo(7))
print(ep.echo("abc"))
print(ep.label(true, 2))
ep = c
print(ep.echo(9))
print(ep.label("z", 4))
ep = e
print(ep.label(false, 5))
let j = J()
let jp: Joiner = j
let d = Dog(n: "d")
let cat = Cat(n: "c")
print(jp.describe(d, 2))
print(jp.describe(cat, 5))
print(jp.join(d, d))
print(jp.join(cat, cat))
let d1 = D1()
let dp: Defaulted = d1
let d2 = D2(6)
let dp2: Defaulted = d2
print(dp.ident(11))
print(dp.ident("made"))
print(dp2.ident(true))
print(d1.ident(42))
print(d2.ident("x"))
