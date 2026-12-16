enum Shape { case none; case circle(Int); case rect(Int, Int) }
struct Box { var value: Int?; var flag: Bool? }
func mk(_ n: Int) -> Int? {
    if n < 0 { return .none }
    return .some(n * 2)
}
func wrapNil() -> Int?? {
    return .some(nil)
}
func wrapNone() -> Int?? {
    return .some(.none)
}
func use(_ value: Int?) -> Int {
    if let v = value { return v }
    return -1
}
let x: Int? = .some(5)
let y: Int? = .none
let z: Int?? = .some(nil)
let w: Int?? = .some(.some(7))
let v: Int?? = .some(.none)
print(x)
print(y)
print(z)
print(w)
print(v)
print(wrapNil())
print(wrapNone())
print(use(.some(9)) + use(.none))
print(.some(4) ?? 0)
print(mk(3) ?? 0)
print(mk(-1) ?? 100)
let box = Box(value: .some(11), flag: .some(true))
print(box.value)
print(box.flag)
let s1: Shape = .none
let s2: Shape = Shape.circle(4)
let s3: Shape = .rect(5, 6)
func area(_ s: Shape) -> Int {
    switch s {
    case .none: return 0
    case .circle(let r): return r * r
    case .rect(let a, let b): return a * b
    }
}
print(area(s1) + area(s2) + area(s3))
switch w {
case .some(.some(let n)): print(n)
case .some(nil): print(-1)
case nil: print(-2)
}
