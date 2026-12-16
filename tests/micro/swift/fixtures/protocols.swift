protocol Shape {
    func area() -> Int
    func scaled(_ k: Int) -> Int
}
class Rect: Shape {
    var w: Int
    var h: Int
    init(_ w: Int, _ h: Int) {
        self.w = w
        self.h = h
    }
    func area() -> Int { return self.w * self.h }
    func scaled(_ k: Int) -> Int { return self.area() * k }
}
class Square: Shape {
    var s: Int
    init(_ s: Int) {
        self.s = s
    }
    func area() -> Int { return self.s * self.s }
    func scaled(_ k: Int) -> Int { return self.area() * k }
}
func areaOf(_ shape: Shape) -> Int {
    return shape.area()
}
class Holder {
    var shape: Shape
    init(_ shape: Shape) {
        self.shape = shape
    }
    func area() -> Int {
        return self.shape.area()
    }
}
let r: Shape = Rect(3, 4)
let s: Shape = Square(5)
print(areaOf(r) + areaOf(s) + r.scaled(2) + s.scaled(3))
let maybe: Shape? = .some(Rect(2, 6))
if let q = maybe {
    print(q.area())
}
let none: Shape? = nil
if none == nil { print(1) }
let h = Holder(Square(7))
print(h.area())
