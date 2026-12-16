func twice(_ x: Int) -> Int { return x * 2 }
actor Counter {
    var value: Int
    var calls: Int
    init(_ start: Int) {
        self.value = start
        self.calls = 0
    }
    func add(_ n: Int) -> Int {
        self.value = self.value + twice(n)
        self.calls = self.calls + 1
        return self.value
    }
    func state() -> Int { return self.calls * 1000 + self.value }
}
actor Ledger {
    var total: Int
    init(_ start: Int) { self.total = start }
    func put(_ x: Int) -> Int {
        self.total = self.total + x
        return self.total
    }
    func reset() { self.total = 0 }
}
let c = Counter(10)
let l = Ledger(-100)
var i = 1
var sum = 0
while i <= 3 {
    sum = sum + (await c.add(i))
    sum = sum + (await l.put(-i))
    i = i + 1
}
await c.add(10000000000)
await l.reset()
print(sum)
print(await c.state())
print(await l.put(7))
