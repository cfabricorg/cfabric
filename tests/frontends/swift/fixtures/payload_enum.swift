enum Shape {
    case none
    case circle(Int)
    case rect(Int, Int)
}
enum Maybe {
    case nothing
    case just(Int)
}
func area(_ s: Shape) -> Int {
    switch s {
    case .none:
        return 0
    case .circle(let r):
        return r * r * 3
    case .rect(let w, let h):
        return w * h
    }
}
func get(_ m: Maybe) -> Int {
    switch m {
    case let .just(x):
        return x
    case .nothing:
        return -1
    }
}
let a: Shape = .none
let b: Shape = Shape.circle(4)
let c: Shape = .rect(5, 6)
print(area(a) + area(b) + area(c) + get(.just(42)) + get(.nothing))
