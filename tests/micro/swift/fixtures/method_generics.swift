struct Tag<T> {
    var count: Int
    func echo(_ x: T) -> T { return x }
    mutating func keep(_ x: T) -> T {
        self.count = self.count + 1
        return x
    }
}
class Box<T> {
    var n: Int
    init(_ n: Int) { self.n = n }
    func echo(_ x: T) -> T { return x }
}
enum Maybe<T> {
    case none
    case just(Int)
    func pass(_ x: T) -> T {
        switch self {
        case .none: return x
        case .just(_): return x
        }
    }
}
protocol Container {
    associatedtype Item
    func get(_ x: Item) -> Item
}
struct TextBox: Container {
    typealias Item = String
    func get(_ x: String) -> String { return "[" + x + "]" }
}
struct IntList: Container {
    typealias Item = [Int]
    func get(_ a: [Int]) -> [Int] {
        var b = a
        b[0] = b[0] + 1
        return b
    }
}
func wrap<C: Container>(_ c: C, _ x: C.Item) -> C.Item { return c.get(x) }
var t = Tag<String>(count: 2)
print(t.echo("a"))
print(t.keep("b"))
print(t.count)
let b = Box<String>(4)
print(b.echo("c"))
let m = Maybe<[Int]>.none
let ma = m.pass([3, 4])
print(ma.count)
let mi = Maybe<String>.just(1)
print(mi.pass("z"))
let tx = TextBox()
print(wrap(tx, "k"))
print(tx.get("q"))
let il = IntList()
let r = wrap(il, [5, 6])
print(r.count * 10 + r[0])
let r2 = il.get([8, 9])
print(r2[0] * 10 + r2[1])
