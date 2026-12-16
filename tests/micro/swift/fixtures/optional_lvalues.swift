struct S {
    var name: String?
    var nums: [Int]?
    var plain: String
    var plainNums: [Int]
    var deep: String??
    var deepArr: [Int]??
    mutating func tag(_ suffix: String, _ add: Int) -> String {
        self.name! += suffix
        self.nums!.append(add)
        self.plain += "!"
        self.plainNums[0] = self.plainNums[0] + 1
        self.deep!! += "?"
        self.deepArr!!.insert(add, at: 1)
        return self.name ?? "nil"
    }
    func score() -> Int {
        if let n = self.nums {
            if let d = self.deepArr {
                if let a = d {
                    return n.count * 100 + a[0] * 10 + a[1]
                }
            }
        }
        return 0
    }
}
class C {
    var s: S
    var label: String?
    init(_ s: S) { self.s = s; self.label = "c" }
    func bump(_ n: Int) -> String {
        var i = 0
        while i < n {
            self.s.nums!.append(i)
            self.label! += "!"
            i = i + 1
        }
        self.s.nums![1] = self.s.nums![1] + 10
        return self.label ?? "nil"
    }
}
var s = S(name: "a", nums: [1, 2], plain: "p", plainNums: [4, 5],
          deep: "d", deepArr: [7, 8])
var t = s
let tag = s.tag("b", 3)
print(tag)
print(s.score())
print(t.name ?? "nil")
print(t.name ?? "nil")
print(t.nums ?? [0])
print(s.plain)
print(t.plain)
print(s.plainNums)
print(t.plainNums)
print(s.deep)
print(t.deep)
print(s.deepArr)
print(t.deepArr)
s.name! = "whole"
print(s.name ?? "nil")
s.nums!.removeLast()
print(s.nums ?? [0])
print(s.nums!.remove(at: 0))
print(s.nums ?? [0])
let c = C(s)
let c2 = c
print(c.bump(2))
print(c2.label ?? "nil")
print(c2.s.nums ?? [0])
print(c.s.nums ?? [0])
var oname: String? = "local"
oname! += "!"
print(oname ?? "nil")
var onums: [Int]? = [1, 2]
onums!.append(5)
onums![0] = 9
print(onums ?? [0])
var deepOpt: String?? = .some(nil)
deepOpt! = "made"
print(deepOpt)
var deepArr: [Int]?? = .some([1])
deepArr!![0] = 6
deepArr!!.removeAll()
print(deepArr)
struct Box<T> { var value: T }
var box = Box<String??>(value: "bx")
box.value! = .some("by")
box.value!! += "!"
print(box.value)
var boxA = Box<[Int]??>(value: [1, 2])
boxA.value!!.append(3)
boxA.value!![0] = 9
print(boxA.value)
