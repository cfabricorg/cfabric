func firstPair() -> Int {
    let pair = [9, 8]
    return pair[0] * 10 + pair[1]
}
var a = [1, 2, 3]
print(a.count)
print(a[0] + a[2])
a[1] = 10
var b = a
b[1] = 20
a = [4, 5, 6]
var i = 0
var sum = 0
while i < a.count {
    sum = sum + a[i]
    i = i + 1
}
print(sum)
print(a[1] + b[1] + firstPair())
var c: [Int] = [7, 8]
print(c.count + c[1])
var d = [1, 2, 3]
var e = [4, 5, 6]
d = e
e[0] = 99
print(d[0] + e[0])
