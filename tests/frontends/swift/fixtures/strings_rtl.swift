func score() -> Int {
    var s = 0
    let a = "cfabric"
    let b = "swift"
    if a != b {
        s = s + 1
    }
    if a.hasPrefix("cf") {
        s = s + 10
    }
    if b.hasSuffix("ft") {
        s = s + 100
    }
    let c = a + "-" + b
    if c == "cfabric-swift" {
        s = s + 1000
    }
    s = s + c.count * 10000
    return s
}
var t = score()
var u = "abc" < "abd"
if u {
    t = t + 100000
}
print(t)
