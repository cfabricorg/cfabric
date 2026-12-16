struct Inner {
    var s: String
    var a: [Int]
}
struct Outer {
    var inner: Inner
    var title: String
}
enum Payload {
    case none
    case text(String)
    case pair([Int], Int)
    func score() -> Int {
        switch self {
        case .none: return 0
        case .text(let s): return s.count * 10
        case .pair(let a, let k): return a.count + a[0] + k
        }
    }
}
func make(_ n: Int) -> Outer {
    var arr = [n, n + 1]
    return Outer(inner: Inner(s: "v" + String(n), a: arr), title: "t" + String(n))
}
var src = "abc"
var arr = [1, 2]
var o = Outer(inner: Inner(s: src, a: arr), title: src)
src += "d"
arr[0] = 99
print(o.inner.s)
print(o.inner.a[0])
print(o.title)
o.inner.s = "changed"
o.title = src
print(o.inner.s)
print(o.title)
var copy = o
copy.inner.s = "copy"
print(o.inner.s)
print(copy.inner.s)
let a = make(1)
let b = make(2)
print(a.inner.s)
print(b.inner.s)
print(a.inner.a[1] * 10 + b.inner.a[0])
var items = [5, 6]
var loc = items
loc.append(7)
print(items.count * 10 + loc.count)
print(Payload.none.score())
print(Payload.text("hello").score())
let p = Payload.pair([3, 4], 2)
print(p.score())
let z = Outer(inner: Inner(s: "q", a: [7]), title: "z")
print(z.inner.s)
print(z.inner.a)
print(z.title)
print(Payload.text("hi"))
