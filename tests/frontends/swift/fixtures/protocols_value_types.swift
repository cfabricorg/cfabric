protocol Shape {
    func area() -> Int
    func describe() -> Int
}
struct Rect: Shape {
    var w: Int
    var h: Int
    func area() -> Int { return self.w * self.h }
    func describe() -> Int { return self.area() + 1 }
}
enum Kind: Shape {
    case none
    case small(Int)
    case big(Int, Int)
    func area() -> Int {
        switch self {
        case .none: return 0
        case .small(let n): return n * n
        case .big(let a, let b): return a * b
        }
    }
    func describe() -> Int { return self.area() * 2 }
}
class Circle: Shape {
    var r: Int
    init(_ r: Int) { self.r = r }
    func area() -> Int { return self.r * self.r * 3 }
    func describe() -> Int { return self.area() + 5 }
}
func use(_ shape: Shape) -> Int { return shape.area() + shape.describe() }
let r: Shape = Rect(w: 3, h: 4)
let k1: Shape = Kind.small(5)
let k2: Shape = Kind.big(2, 3)
let k0: Shape = Kind.none
let c: Shape = Circle(2)
print(use(r) + use(k1) + use(k2) + use(k0) + use(c))
let maybe: Shape? = .some(Rect(w: 2, h: 5))
if let s = maybe { print(s.area()) }
print(r.area() + k1.describe())
let p = Rect(w: 7, h: 2)
print(p.area(), p.describe())
