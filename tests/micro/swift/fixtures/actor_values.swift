struct Point { var x: Int; var y: Int }
actor Box {
    var p: Point
    var flag: Bool
    var maybe: Int?
    init(_ x: Int) {
        self.p = Point(x: x, y: 2)
        self.flag = true
        self.maybe = nil
    }
    func move(_ d: Int) -> Int {
        self.p.x = self.p.x + d
        if self.flag {
            self.flag = false
            return self.p.x * 10 + self.p.y
        }
        return self.p.x
    }
    func set(_ v: Int) -> Int {
        self.maybe = .some(v)
        if let m = self.maybe { return m }
        return -1
    }
}
let b = Box(3)
print(await b.move(4))
print(await b.move(1))
print(await b.set(9))
