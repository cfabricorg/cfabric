struct Pair { var x: Int; var y: Int }
protocol Maker {
    func make(_ n: Int) -> Pair
    func sum(_ p: Pair) -> Int
}
class MakerImpl: Maker {
    var base: Int
    init(_ base: Int) { self.base = base }
    func make(_ n: Int) -> Pair { return Pair(x: n, y: self.base) }
    func sum(_ p: Pair) -> Int { return p.x + p.y + self.base }
}
func use(_ m: Maker) -> Int {
    let p = m.make(3)
    return p.x + p.y + m.sum(p)
}
print(use(MakerImpl(4)))
