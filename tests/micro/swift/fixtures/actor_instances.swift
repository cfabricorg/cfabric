actor Counter {
    var v: Int
    init(_ s: Int) { self.v = s }
    func add(_ n: Int) -> Int {
        self.v = self.v + n
        return self.v
    }
}
let a = Counter(10)
let b = Counter(100)
let alias = a
print(await a.add(1))
print(await b.add(2))
print(await alias.add(3))
print(await b.add(4))
print(await a.add(5))
