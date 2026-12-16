let n = 42
print("n=\(n)")
print("neg=\(0 - 7)")
print("zero=\(0)")
print("nested=\(n + 1) and \("abc")")
print("empty=\(String(0))")
func double(_ x: Int) -> Int { return x * 2 }
print("call=\(double(21))")
var s = "pre"
s = "\(s)-post"
print(s)
print("\(String(12345))".count)
print("\(12345)".hasPrefix("123"))
print("a\("b\(n)")c")
print("\(999999999999)")
if "v=\(n)" == "v=42" { print("eq") }
print(String(-98765))
print("x" + String(7) + "y")
print("\(n)\(n)\(n)")
