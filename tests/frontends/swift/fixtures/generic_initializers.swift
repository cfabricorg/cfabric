protocol Scorable {
    func score() -> Int
}
struct A: Scorable {
    var v: Int
    func score() -> Int { return self.v }
}
struct B: Scorable {
    var v: Int
    func score() -> Int { return self.v * 2 + 1 }
}
class Wrap {
    var value: Int
    init<T: Scorable>(_ x: T) {
        self.value = x.score()
    }
}
class Box<T> {
    var item: T
    var tag: Int
    init<U: Scorable>(_ t: T, _ u: U) {
        self.item = t
        self.tag = u.score()
    }
}
class Pair<T> {
    var a: T
    var b: T
    init<U>(_ x: T, _ y: U) where U == T {
        self.a = x
        self.b = y
    }
}
let wa = Wrap(A(v: 5))
let wb = Wrap(B(v: 4))
print(wa.value)
print(wb.value)
let b1 = Box<String>("hello", A(v: 7))
print(b1.item)
print(b1.tag)
let b2: Box<Int> = Box<Int>(42, B(v: 3))
print(b2.item + b2.tag)
let b3 = Box("implicit", B(v: 6))
print(b3.item)
print(b3.tag)
let p1 = Pair(1, 2)
print(p1.a + p1.b)
let p2 = Pair("x", "y")
print(p2.a + p2.b)
