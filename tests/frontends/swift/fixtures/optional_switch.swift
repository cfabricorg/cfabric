func describe(_ x: Int?) -> Int {
    switch x {
    case nil:
        return -1
    case .some(let v):
        return v * 2
    }
}
func alt(_ x: Int?) -> Int {
    switch x {
    case .none:
        return 0
    case let v?:
        return v + 10
    }
}
func lit(_ x: Int?) -> Int {
    switch x {
    case 1?:
        return 111
    case 2?:
        return 222
    default:
        return 333
    }
}
struct P { var x: Int; var y: Int }
func optstruct(_ p: P?) -> Int {
    switch p {
    case nil:
        return 0
    case let q?:
        return q.x + q.y
    }
}
let a: Int? = 5
let b: Int? = nil
let one: Int? = 1
let two: Int? = 2
print(describe(a) + describe(b) + alt(a) + alt(b) + lit(one) + lit(two) + lit(b) + lit(a) + optstruct(P(x: 3, y: 4)) + optstruct(nil))
