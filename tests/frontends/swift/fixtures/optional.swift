func maybe(_ n: Int) -> Int? {
    if n < 0 { return nil }
    return n * 2
}
func value(_ n: Int) -> Int {
    if let v = maybe(n) {
        return v
    } else {
        return -1
    }
}
let x: Int? = maybe(5)
let y: Int? = nil
print(value(5) + value(-3) + (x ?? 0) + (y ?? 7) + (x! - 10))
