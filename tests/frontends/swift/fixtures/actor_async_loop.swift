actor Counter {
    var v: Int
    init(_ s: Int) { self.v = s }
    func add(_ n: Int) -> Int {
        self.v = self.v + n
        return self.v
    }
}
let a = Counter(10)
var i = 1
var sum = 0
while i <= 3 {
    async let r = await a.add(i)
    sum = sum + (await r)
    i = i + 1
}
print(sum)
print(await a.add(0))
