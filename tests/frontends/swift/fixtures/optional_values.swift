func show(_ s: String?) -> String {
    if let v = s {
        return "some:" + v
    }
    return "nil"
}
func pick(_ s: String?, _ fallback: String) -> String {
    return s ?? fallback
}
func makeOpt(_ n: Int) -> String? {
    if n < 0 { return nil }
    return "n" + String(n)
}
struct S {
    var name: String?
    var nums: [Int]?
}
class C {
    var name: String?
    var nums: [Int]?
    init(_ n: String?, _ a: [Int]?) { self.name = n; self.nums = a }
}
protocol P {
    var tag: String? { get set }
    var data: [Int]? { get }
}
struct SP: P {
    var tag: String?
    var data: [Int]?
}
class CP: P {
    var tag: String?
    var data: [Int]?
    init(_ t: String?, _ d: [Int]?) { self.tag = t; self.data = d }
}
var a: String? = "hello"
var b: String? = nil
print(a)
print(b)
print(show(a))
print(show(b))
print(pick(nil, "fallback"))
print(pick("given", "fallback"))
print(makeOpt(5))
print(makeOpt(-1))
print(a == "hello")
print(a == "no")
print(a != nil)
print(a == b)
var copy = a
a = "changed"
print(copy)
print(a)
var arr: [Int]? = [1, 2, 3]
var arrNil: [Int]? = nil
print(arr)
print(arrNil)
print(arr ?? [9])
print(arrNil ?? [4, 5])
if let vals = arr {
    print(vals.count * 10 + vals[1])
}
if let vals = arrNil {
    print(vals.count)
} else {
    print("no arr")
}
var arrCopy = arr
arr = [7]
print(arrCopy)
print(arr)
print(arr == [7])
print(arr == arrCopy)
var s = S(name: "sname", nums: [8, 9])
print(s.name)
print(s.nums)
s.name = nil
s.nums = [1]
print(s.name)
print(s.nums)
let c = C("cname", nil)
print(c.name)
print(c.nums)
c.name = "next"
c.nums = [5, 6]
print(c.name)
print(c.nums)
var p: P = SP(tag: "stag", data: [2, 3])
print(p.tag)
print(p.data)
p.tag = nil
print(p.tag)
let cp: P = CP(nil, [4])
print(cp.tag)
print(cp.data)
struct Box<T> {
    var value: T
}
let b1 = Box<String?>(value: "box")
print(b1.value)
var raw: String? = nil
raw = "made"
print(raw)
let out = makeOpt(8)!
print(out)
