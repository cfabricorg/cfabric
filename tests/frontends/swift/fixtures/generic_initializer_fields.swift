protocol Named {
    var name: String { get }
    func weight() -> Int
}
struct Dog: Named {
    var name: String
    var size: Int
    func weight() -> Int { return self.size }
}
struct Cat: Named {
    var name: String
    var size: Int
    func weight() -> Int { return self.size * 2 }
}
class Registry {
    var summary: String
    var total: Int
    var tags: [Int]
    var maybe: String?
    init<T: Named>(_ x: T, _ base: Int) {
        self.summary = x.name + ":" + String(x.weight() + base)
        self.total = x.weight() + base
        self.tags = [base, x.weight()]
        self.maybe = x.name
    }
    func describe() -> String {
        return self.summary + "/" + String(self.total) + "/" + String(self.tags[0] + self.tags[1]) + "/" + (self.maybe ?? "nil")
    }
}
class Holder<T> {
    var value: T
    var count: Int
    init<U: Named>(_ v: T, _ item: U, _ n: Int) where U: Named {
        self.value = v
        self.count = item.weight() * n + item.name.count
    }
}
var r1 = Registry(Dog(name: "d", size: 4), 3)
print(r1.describe())
var r2 = Registry(Cat(name: "c", size: 5), 2)
print(r2.describe())
let h1 = Holder<String>("tag", Dog(name: "dd", size: 6), 2)
print(h1.value)
print(h1.count)
let h2 = Holder([1, 2], Cat(name: "cc", size: 2), 3)
print(h2.count)
let h3: Holder<Int?> = Holder<Int?>(nil, Dog(name: "x", size: 1), 4)
print(h3.value ?? 9)
print(h3.count)
