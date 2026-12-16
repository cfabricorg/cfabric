class Account {
    var name: String
    var scores: [Int]
    init(_ name: String, _ scores: [Int]) {
        self.name = name
        self.scores = scores
    }
    func summary() -> String {
        return self.name + ":" + String(self.scores.count)
    }
    func rename(_ n: String) -> String {
        self.name = n
        return self.name + n
    }
}
protocol Tagged {
    var title: String { get set }
    var data: [Int] { get }
}
struct StructTag: Tagged {
    var title: String
    var data: [Int]
}
class ClassTag: Tagged {
    var title: String
    var data: [Int]
    init(_ t: String, _ d: [Int]) { self.title = t; self.data = d }
}
struct Box<T> {
    var value: T
    func get() -> T { return self.value }
    mutating func set(_ v: T) -> T {
        self.value = v
        return self.value
    }
}
class Cell<T> {
    var value: T
    init(_ v: T) { self.value = v }
    func get() -> T { return self.value }
    func set(_ v: T) -> T { self.value = v; return self.value }
}
enum Maybe<T> {
    case none
    case some(T)
    func value(_ fallback: T) -> T {
        switch self {
        case .none: return fallback
        case .some(let v): return v
        }
    }
}
var a = Account("alice", [1, 2, 3])
var b = a
print(a.summary())
print(a.rename("bob"))
print(b.name)
a.name = "carol"
print(a.name)
print(b.name)
var arr = [4, 5]
a.scores = arr
arr[0] = 40
print(a.scores.count * 10 + a.scores[0])
var st: Tagged = StructTag(title: "st", data: [1, 2])
print(st.title)
print(st.data.count)
st.title = "next"
print(st.title)
let ct: Tagged = ClassTag("ct", [3, 4, 5])
print(ct.title)
print(ct.data[2])
var b1 = Box(value: "one")
print(b1.get())
print(b1.set("two"))
let b2 = Box(value: [8, 9])
print(b2.get().count)
let c1 = Cell("cell")
print(c1.get())
let c2 = Cell([6, 7])
print(c2.get()[1])
let m1 = Maybe<String>.some("maybe")
print(m1.value("no"))
let m2: Maybe<[Int]> = .none
print(m2.value([1, 2, 3]).count)
let c3 = Cell([1])
print(c3.set([2, 3]).count)
