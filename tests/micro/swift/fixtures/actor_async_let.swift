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
actor Echo {
    var bias: Int
    init(_ b: Int) { self.bias = b }
    func ping(_ n: Int) -> Int { return n + self.bias }
}
let a = Counter(0)
let b = Echo(100)
async let r1 = a.add(1)
async let r2 = b.ping(1)
async let r3 = a.add(2)
async let r4 = a.add(3)
async let r5 = a.add(4)
async let r6 = a.add(5)
async let r7 = a.add(6)
async let r8 = b.ping(2)
var s = await r8
s = s + (await r2)
s = s + (await r1)
s = s + (await r3)
s = s + (await r4)
s = s + (await r5)
s = s + (await r6)
s = s + (await r7)
print(s + (await a.get()) * 1000)
print(await r1)
