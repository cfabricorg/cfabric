func show(_ s: String??) -> String {
    if let x = s {
        if let v = x { return "some:" + v }
        return "some:nil"
    }
    return "nil"
}
func pick(_ s: String??, _ fb: String) -> String? {
    return s ?? fb
}
func make(_ n: Int) -> String?? {
    if n < 0 { return nil }
    if n == 0 { return .some(nil) }
    return "n" + String(n)
}
func makeA(_ n: Int) -> [Int]?? {
    if n < 0 { return nil }
    if n == 0 { return .some(nil) }
    return [n, n + 1]
}
let a: String?? = "x"
let b: String?? = nil
let d: String?? = .some(nil)
let e: String?? = .some("y")
print(a)
print(b)
print(d)
print(e)
print(show(a))
print(show(d))
print(show(b))
print(pick(a, "fb") ?? "nil")
print(pick(d, "fb") ?? "nil")
print(pick(b, "fb") ?? "nil")
print(a == "x")
print(a == e)
print(a == d)
print(d == .some(nil))
print(b == nil)
var c = a
c = .some("z")
print(a)
print(c)
print(a != c)
let m1 = make(5)
let m0 = make(0)
let mn = make(-1)
print(m1)
print(m0)
print(mn)
let arr: [Int]?? = [1, 2]
let arrNil: [Int]?? = nil
let arrSomeNil: [Int]?? = .some(nil)
print(arr)
print(arrNil)
print(arrSomeNil)
print(arr == [1, 2])
print(arr == arrNil)
print(arrSomeNil == .some(nil))
if let x = arr {
    if let y = x { print(y.count * 10 + y[1]) } else { print("inner nil") }
}
if let x = arrSomeNil {
    if let y = x { print(y.count) } else { print("inner nil") }
}
var rr = makeA(3)
if let x = rr {
    if let y = x { print(y[0] + y[1]) }
}
print(rr ?? [9])
