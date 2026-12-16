struct S {
    var name: String?
    var nums: [Int]?
    mutating func set(_ n: String?, _ a: [Int]?) -> String? {
        self.name = n
        self.nums = a
        return self.name
    }
    func value() -> String {
        if let n = self.name { return n }
        return "none"
    }
}
class C {
    var s: S
    init(_ s: S) { self.s = s }
    func rename(_ n: String?) -> String? {
        self.s.name = n
        return self.s.name
    }
}
enum E {
    case none
    case text(String?)
    case list([Int]?)
    func describe() -> String {
        switch self {
        case .none: return "none"
        case .text(let s):
            if let v = s { return "t:" + v }
            return "t:nil"
        case .list(let a):
            if let v = a { return "l:" + String(v.count) }
            return "l:nil"
        }
    }
}
func id<T>(_ x: T) -> T { return x }
func optArray(_ a: [Int]?) -> Int {
    if let v = a { return v.count * 10 + v[0] }
    return -1
}
var s = S(name: "abc", nums: [1, 2])
var t = s
s.name = "xyz"
s.nums = nil
print(s.name ?? "nil")
print(t.name ?? "nil")
print(t.nums ?? [9])
print(s.value())
var r = s.set(nil, [3, 4])
print(r ?? "was nil")
print(s.name ?? "nil")
print(s.nums ?? [0])
let c = C(S(name: "base", nums: nil))
print(c.rename("new") ?? "nil")
print(c.rename(nil) ?? "nil")
print(c.s.value())
let e1 = E.text("hello")
let e2: E = .text(nil)
let e3 = E.list([1, 2, 3])
let e4: E = .list(nil)
print(e1.describe())
print(e2.describe())
print(e3.describe())
print(e4.describe())
let so: String? = "str"
print(id(so) ?? "x")
var oa: [Int]? = [4, 5]
print(optArray(oa))
print(optArray(nil))
let io = id(oa)
print(io ?? [9])
struct Wrap {
    var value: String?
}
let w = Wrap(value: "w")
print(w.value ?? "nil")
var wv = w.value
wv = nil
print(w.value ?? "nil")
print(wv ?? "nil")
let ss: S? = S(name: "deep", nums: [7])
if let x = ss {
    print(x.value())
    print(x.nums ?? [0])
}
