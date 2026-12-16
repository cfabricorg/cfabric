func score() -> Int {
    let x = "abc"
    let y = "abd"
    var s = 0
    if x < y { s = s + 1 }
    if y > x { s = s + 10 }
    if x != y { s = s + 100 }
    if x == x { s = s + 1000 }
    if x.hasPrefix("ab") { s = s + 10000 }
    if y.hasSuffix("bd") { s = s + 100000 }
    return s
}
print(score())
let esc = "a\tb\nc\\d\"e"
print(esc.count)
print(esc == "a\tb\nc\\d\"e")
print("".isEmpty)
print("x".isEmpty)
print("" == "")
print("a" < "aa")
print("aa" > "a")
print("ab" < "b")
print("b" < "ab")
print("".hasPrefix(""))
print("abc".hasSuffix(""))
var v = "start"
v = v + "-middle"
v = "end"
print(v.count)
print(v == "end")
print(v >= "end")
print(v <= "end")
print("a" < "")
