var s = "a-b-c"
print(s.replacingOccurrences(of: "-", with: "+"))
print("aaa".replacingOccurrences(of: "aa", with: "b"))
print("abc".replacingOccurrences(of: "z", with: "!"))
print("abc".replacingOccurrences(of: "", with: "!"))
print("a-b-c".replacingOccurrences(of: "-", with: ""))
print("xx".replacingOccurrences(of: "x", with: "long"))
print("hello world".replacingOccurrences(of: "l", with: "LL"))
var long10 = "0123456789"
print("aaaaaaaaaa".replacingOccurrences(of: "a", with: long10).count)
print("abcdef".replacingOccurrences(of: "cd", with: "XY").uppercased())
print("abc".replacingOccurrences(of: "b", with: "LONG").lowercased())
