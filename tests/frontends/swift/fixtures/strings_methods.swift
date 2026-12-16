let s = "Cfabric"
print(s.contains("fab"))
print(s.contains("xyz"))
print(s.contains(""))
print("".contains(""))
print("".contains("x"))
print("aaa".contains("aa"))
print("abc".contains("abcd"))
print("abc".contains("abc"))
print(s.uppercased())
print(s.lowercased())
print("aBc123!".uppercased())
print("aBc123!".lowercased())
print("".uppercased().count)
print("ABC".lowercased() == "abc")
print("hello".uppercased().contains("ELL"))
var t = "ab"
t += "cd"
print(t)
t += "ef"
print(t)
print(t.count)
var u = "x"
u += t
print(u)
print(u.uppercased())
if t.hasPrefix("ab") { print("prefix") }
print("cf" + "abric".uppercased())
