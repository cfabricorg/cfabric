enum Maybe { case nothing; case just(Int) }
func optEnum(_ n: Int) -> Maybe? {
    if n < 0 { return nil }
    if n == 0 { return .nothing }
    return .just(n)
}
func classify(_ n: Int) -> Int {
    switch optEnum(n) {
    case nil: return -1
    case .some(.nothing): return 0
    case .some(.just(let v)): return v * 2
    }
}
func innerOpt(_ n: Int) -> Int? {
    if n < 0 { return nil }
    return n
}
func doubleOpt(_ n: Int) -> Int?? {
    if n < -10 { return nil }
    return innerOpt(n)
}
func classify2(_ n: Int) -> Int {
    switch doubleOpt(n) {
    case nil: return -2
    case .some(nil): return -1
    case .some(.some(let v)): return v + 10
    }
}
func pairOpt(_ n: Int) -> (Int, Int)? {
    if n < 0 { return nil }
    return (n, n + 1)
}
func classifyTuple(_ n: Int) -> Int {
    switch pairOpt(n) {
    case nil: return -100
    case .some((let a, let b)): return a * 10 + b
    }
}
func classifyLit(_ n: Int) -> Int {
    switch doubleOpt(n) {
    case .some(.some(1)): return 111
    default: return 7
    }
}
print(classify(5) + classify(0) + classify(-1))
print(classify2(6) + classify2(-5) + classify2(-20))
print(classifyTuple(3) + classifyTuple(-1))
print(classifyLit(3) + classifyLit(1))
