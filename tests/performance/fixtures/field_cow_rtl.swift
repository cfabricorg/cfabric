struct Record {
    var label: String
    var values: [Int]
}
var r = Record(label: "alpha", values: [1, 2, 3])
let copy = r
r.label = "beta"
r.values[1] = 9
print(copy.label)
print(copy.values[1])
print(r.label)
print(r.values[1])
