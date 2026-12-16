protocol Container {
    associatedtype Item
    func get() -> Item
}
protocol Named {
    var tag: Int { get }
    func name() -> Int
}
struct Box<T>: Container {
    typealias Item = T
    var value: T
    func get() -> T { return self.value }
}
struct Both: Container, Named {
    typealias Item = Int
    var value: Int
    var tag: Int
    func get() -> Int { return self.value }
    func name() -> Int { return self.tag + 1 }
}
class Cell: Container {
    typealias Item = Int
    var value: Int
    init(_ v: Int) { self.value = v }
    func get() -> Int { return self.value }
}
func extract<C: Container>(_ c: C) -> C.Item { return c.get() }
func echo<C: Container>(_ c: C, _ v: C.Item) -> C.Item {
    let x: C.Item = v
    return x
}
func pick<T: Container & Named>(_ x: T) -> T.Item { return x.get() }
func addTag<T>(_ x: T) -> Int where T: Named { return x.tag + x.name() }
struct Holder<T: Container> {
    var value: T
    var item: T.Item
    func itemValue() -> T.Item { return self.item }
    func inner() -> T.Item { return self.value.get() }
}
struct Wrapper<T: Container> {
    var inner: T
    func read() -> T.Item { return self.inner.get() }
}
var b = Box(value: 5)
print(extract(b))
print(echo(b, 7))
print(b.get())
let both = Both(value: 8, tag: 3)
print(pick(both))
print(addTag(both))
let c = Cell(9)
print(extract(c))
let h = Holder(value: Box(value: 10), item: 11)
print(h.itemValue())
print(h.inner())
let w = Wrapper(inner: b)
print(w.read())
let hb = Holder<Box<Int>>(value: Box<Int>(value: 12), item: 13)
print(hb.itemValue())
print(hb.inner())
