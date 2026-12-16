actor Counter {
    var v: Int
    var total: Int
    init(_ s: Int) { self.v = s; self.total = 0 }
    func add(_ n: Int) -> Int {
        self.v = self.v + n
        self.total = self.total + n
        return n * 2
    }
    func get() -> Int { return self.v }
}
let a = Counter(0)
async let r1 = a.add(1)
async let r2 = a.add(2)
async let r3 = a.add(3)
async let r4 = a.add(4)
var s = await r4
s = s + (await r3)
s = s + (await r2)
s = s + (await r1)
print(s + (await a.get()) * 1000)
print(await r1)
