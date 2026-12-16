protocol Counterish {
    var value: Int { get set }
    var tag: Int { get }
    mutating func bump(_ n: Int) -> Int
    func total() -> Int
}
struct Counter: Counterish {
    var value: Int
    let tag: Int
    mutating func bump(_ n: Int) -> Int {
        self.value = self.value + n
        return self.value
    }
    func total() -> Int { return self.value * 2 }
}
class Box: Counterish {
    var value: Int
    let tag: Int
    init(_ v: Int, _ t: Int) {
        self.value = v
        self.tag = t
    }
    func bump(_ n: Int) -> Int {
        self.value = self.value + n
        return self.value
    }
    func total() -> Int { return self.value * 3 }
}
func readTotal(_ c: Counterish) -> Int { return c.value + c.tag + c.total() }
var c: Counterish = Counter(value: 5, tag: 1)
print(c.value)
print(c.tag)
print(c.bump(2))
print(c.value)
print(readTotal(c))
var c2 = c
c.value = 100
print(c.value)
print(c2.value)
print(c.bump(1))
print(c.value)
var b: Counterish = Box(10, 2)
print(b.value + b.tag)
print(b.bump(3))
print(b.value)
b.value = 20
print(b.value)
