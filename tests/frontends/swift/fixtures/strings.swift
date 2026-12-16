let a = "hello"
print(a.count)
print(a.isEmpty)
let b = ""
print(b.count)
print(b.isEmpty)
let c = "hello, " + "world"
print(c.count)
print(c == "hello, world")
print(c != "hello")
print(c < "hello, xyz")
print(c <= "hello, world")
print(c > "abc")
print(c >= "hello, world")
print(a.hasPrefix("he"))
print(a.hasPrefix("lo"))
print(a.hasSuffix("lo"))
print(a.hasSuffix("he"))
var d = a
d = d + "!"
print(d.count)
print(d == "hello!")
var e = "abc"
e = "x"
print(e.count)
print(e == "x")
