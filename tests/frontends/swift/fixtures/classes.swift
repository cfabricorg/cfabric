struct Point { var x: Int; var y: Int }
class Node {
    var value: Int
    var next: Node?
    var point: Point
    init(_ value: Int, _ point: Point) {
        self.value = value
        self.next = nil
        self.point = point
    }
    func add(_ n: Int) -> Int {
        self.value = self.value + n
        return self.value
    }
    func bump() -> Int {
        return self.add(2) + 1
    }
}
class Pair {
    var a: Node
    var b: Node
    init(_ a: Node, _ b: Node) {
        self.a = a
        self.b = b
    }
    func sum() -> Int {
        return self.a.value + self.b.value
    }
}
func run() -> Int {
    let n = Node(3, Point(x: 4, y: 5))
    let alias = n
    let r = alias.bump()
    let m = Node(10, Point(x: 1, y: 1))
    n.next = .some(m)
    n.point.x = 9
    var total = r + n.value + n.point.x + n.point.y
    if let q = n.next {
        total = total + q.value
    }
    let p = Pair(n, m)
    total = total + p.sum()
    return total
}
func identityCheck() -> Int {
    let a = Node(1, Point(x: 2, y: 3))
    let b = Node(1, Point(x: 2, y: 3))
    let c = a
    var r = 0
    if a === b { r = r + 1 }
    if a !== b { r = r + 2 }
    if a === c { r = r + 4 }
    return r
}
print(run() + identityCheck())
let maybe: Node? = .some(Node(7, Point(x: 1, y: 1)))
if let p = maybe {
    print(p.add(1))
}
let none: Node? = nil
if none == nil { print(1) }
