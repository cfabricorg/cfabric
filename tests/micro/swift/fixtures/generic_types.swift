struct Box<T> {
    var value: T
    func get() -> T { return self.value }
    mutating func set(_ v: T) -> T {
        self.value = v
        return v
    }
}
struct Pair<A, B> {
    var a: A
    var b: B
    func first() -> A { return self.a }
}
struct MaybeBox<T> { var value: T? }
class Cell<T> {
    var value: T
    init(_ v: T) { self.value = v }
    func get() -> T { return self.value }
    func set(_ v: T) -> T { self.value = v; return v }
}
enum Maybe<T> {
    case none
    case just(T)
    func getOr(_ fallback: T) -> T {
        switch self {
        case .none: return fallback
        case .just(let v): return v
        }
    }
}
var b = Box(value: 7)
print(b)
print(b.get())
print(b.set(9))
print(b.get())
var bi: Box<Int> = Box<Int>(value: 11)
print(bi.get())
var bb = Box(value: true)
print(bb)
print(bb.get())
var p = Pair(a: 3, b: false)
print(p.first())
print(p.b)
let q = Pair<Int, Bool>(a: 5, b: true)
print(q.first())
let mb = MaybeBox(value: 12)
print(mb.value)
let c = Cell(5)
print(c.get())
print(c.set(8))
print(c.get())
let m: Maybe<Int> = Maybe<Int>.just(6)
print(m)
print(m.getOr(0))
let n = Maybe<Int>.just(9)
print(n.getOr(0))
let z: Maybe<Int> = Maybe<Int>.none
print(z)
print(z.getOr(4))
