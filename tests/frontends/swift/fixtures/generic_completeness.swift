protocol Container {
    associatedtype Item
    func get() -> Item
}
protocol Named {
    associatedtype Value
    var val: Value { get }
    func read() -> Value
}
struct IntBox: Container {
    var v: Int
    func get() -> Int { return self.v }
}
struct TextBox: Container {
    var s: String
    func get() -> String { return self.s }
}
struct Inferred: Named {
    var val: Int
    func read() -> Int { return self.val }
}
struct PropInferred: Named {
    var val: String
    func read() -> String { return self.val }
}
func readInt<C: Container>(_ c: C) -> Int where C.Item == Int {
    return c.get()
}
func readItem<C: Container>(_ c: C) -> C.Item where C.Item == Int {
    return c.get()
}
func sum<C: Container>(_ a: C, _ b: C) -> Int where C.Item == Int {
    return a.get() + b.get()
}
func showNamed<N: Named>(_ n: N) -> N.Value {
    return n.read()
}
struct Pair<T: Container> where T.Item == Int {
    var c: T
    func value() -> Int { return self.c.get() }
}
struct Box<T> {
    var value: T
    func get() -> T { return self.value }
    func echo<U>(_ u: U) -> U { return u }
    func pick<U>(_ t: T, _ u: U) -> T { return t }
    mutating func setBoth<U>(_ t: T, _ u: U) -> U {
        self.value = t
        return u
    }
    func mapOuter<U>(_ u: U) -> T {
        return self.value
    }
}
class Cell<T> {
    var value: T
    init(_ v: T) { self.value = v }
    func echo<U>(_ u: U) -> U { return u }
    func mix<U>(_ t: T, _ u: U) -> T { return t }
}
enum Maybe<T> {
    case none
    case some(T)
    func echo<U>(_ u: U) -> U { return u }
    func pick<U>(_ t: T, _ u: U) -> U {
        switch self {
        case .none: return u
        case .some(let v): return u
        }
    }
}
struct GenBox<T>: Container {
    var v: T
    func get() -> T { return self.v }
}
struct ConstrainedBox<T: Container> {
    var c: T
    func id<U>(_ u: U) -> U { return u }
    func item() -> T.Item { return self.c.get() }
}
print(readInt(IntBox(v: 7)))
print(readItem(IntBox(v: 8)))
print(sum(IntBox(v: 4), IntBox(v: 5)))
print(showNamed(Inferred(val: 9)))
print(showNamed(PropInferred(val: "prop")))
print(Pair(c: IntBox(v: 10)).value())
var b = Box(value: 3)
print(b.get())
print(b.echo("hello"))
print(b.echo(12))
print(b.pick(4, "ignored"))
print(b.setBoth(6, true))
print(b.value)
print(b.mapOuter("x"))
let c = Cell("cell")
print(c.echo(5))
print(c.mix("m", 6))
var m = Maybe<Int>.some(2)
print(m.echo("e"))
print(m.pick(1, "u"))
let z: Maybe<Int> = .none
print(z.pick(1, "v"))
func showContainer<C: Container>(_ c: C) -> C.Item { return c.get() }
let gb = GenBox(v: "inferred")
print(showContainer(gb))
let gbi = GenBox(v: 21)
print(showContainer(gbi))
let cbox = ConstrainedBox(c: IntBox(v: 11))
print(cbox.id("cid"))
print(cbox.id(13))
print(cbox.item())
