func isEven(_ n: Int) -> Bool {
    return n % 2 == 0
}
func check(_ n: Int) -> Int {
    if isEven(n) && n > 0 {
        return 1
    }
    if isEven(n) || n < 0 {
        return 2
    }
    return 3
}
let a: Bool = true
let b: Bool = false
let c: Bool? = a
let d: Bool? = nil
let e: Bool? = true
print(a)
print(b)
print(!a)
print(a && b)
print(a || b)
print(1 < 2, 2 < 1, 3 == 3, 3 != 3, true == false, true != false)
print(c)
print(d)
var extra = 0
if c == e { extra = extra + 10 }
if d == nil { extra = extra + 20 }
if a != b { extra = extra + 30 }
print(extra)
print(check(4) + check(-3) + check(1))
var i = 0
var s = 0
while i < 5 && !(i == 2) {
    s = s + i
    i = i + 1
}
print(s)
