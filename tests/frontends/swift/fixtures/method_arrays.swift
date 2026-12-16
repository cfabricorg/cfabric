struct ArrayOps {
    var bias: Int
    func sum(_ a: [Int]) -> Int {
        var s = 0
        for x in a { s = s + x }
        return s + self.bias
    }
    func doubled(_ a: [Int]) -> [Int] {
        var b = a
        var i = 0
        while i < b.count {
            b[i] = b[i] * 2
            i = i + 1
        }
        return b
    }
    mutating func bump(_ a: [Int]) -> [Int] {
        self.bias = self.bias + a.count
        return a
    }
    mutating func scaled(_ a: [Int], _ k: Int) -> [Int] {
        var b = a
        var i = 0
        while i < b.count {
            b[i] = b[i] * k + self.bias
            i = i + 1
        }
        self.bias = self.bias + 1
        return b
    }
}
class Holder {
    var x: Int
    init(_ x: Int) { self.x = x }
    func firstPlus(_ a: [Int]) -> Int { return a[0] + self.x }
    func appendCopy(_ a: [Int], _ n: Int) -> [Int] {
        var b = a
        b.append(n + self.x)
        return b
    }
}
enum Mode {
    case off
    case on(Int)
    func pick(_ a: [Int]) -> [Int] {
        switch self {
        case .off: return a
        case .on(let k):
            var b = a
            b[0] = b[0] + k
            return b
        }
    }
    mutating func advance(_ a: [Int]) -> Int {
        switch self {
        case .off: self = .on(3); return a.count + a[0]
        case .on(let k): self = .off; return a.count + k
        }
    }
}
protocol P {
    func tag(_ a: [Int]) -> Int
    func twice(_ a: [Int]) -> Int
    mutating func step(_ a: [Int], _ s: String) -> String
}
extension P {
    func twice(_ a: [Int]) -> Int { return self.tag(a) + self.tag(a) }
}
struct SA: P {
    var base: Int
    func tag(_ a: [Int]) -> Int { return a[0] + self.base }
    mutating func step(_ a: [Int], _ s: String) -> String {
        self.base = self.base + a.count
        return s + String(self.base) + String(a[0])
    }
}
struct EmptyP: P {
    var n: Int
    func tag(_ a: [Int]) -> Int { return a.count + self.n }
    mutating func step(_ a: [Int], _ s: String) -> String {
        self.n = self.n + a[0]
        return s + String(self.n)
    }
}
class CA: P {
    var base: Int
    init(_ base: Int) { self.base = base }
    func tag(_ a: [Int]) -> Int { return a[1] + self.base }
    func step(_ a: [Int], _ s: String) -> String {
        self.base = self.base + 1
        return s + String(a[0]) + String(self.base)
    }
}
var ops = ArrayOps(bias: 5)
print(ops.sum([1, 2, 3]))
let d = ops.doubled([2, 4])
print(d.count * 100 + d[0] + d[1])
let b = ops.bump([7, 8])
print(b.count * 10 + b[1] + ops.bias)
let sc = ops.scaled([1, 2], 3)
print(sc[0] * 100 + sc[1] * 10 + ops.bias)
let h = Holder(10)
print(h.firstPlus([4, 5]))
let ac = h.appendCopy([1, 2], 3)
print(ac.count * 100 + ac[2])
var m = Mode.on(5)
let p1 = m.pick([1, 2])
print(p1[0] * 10 + p1[1])
print(m.advance([1, 2, 3]))
print(m.pick([9]).count)
let p: P = SA(base: 4)
print(p.twice([2, 3]))
print(p.tag([4, 5]))
let pe: P = EmptyP(n: 1)
print(pe.twice([1, 2, 3]))
let pc: P = CA(6)
print(pc.twice([1, 2]))
var sp: P = SA(base: 2)
print(sp.step([4, 5], "m"))
print(sp.step([6], "m"))
var ep: P = EmptyP(n: 2)
print(ep.step([7], "e"))
var cp: P = CA(9)
print(cp.step([8], "c"))
