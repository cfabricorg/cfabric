func firstPair() -> Int {
    let pair = [9, 8]
    return pair[0] * 10 + pair[1]
}
var a = [1, 2, 3]
a[1] = 10
var b = a
b[1] = 20
var i = 0
var sum = 0
while i < a.count {
    sum = sum + a[i]
    i = i + 1
}
var c: [Int] = [7, 8]
var d = [1, 2, 3]
var e = [4, 5, 6]
d = e
e[0] = 99
print(a.count * 1000 + sum * 10 + b[1] + c[1] + firstPair() + d[0] + e[0])
