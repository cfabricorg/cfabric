func greet(_ name: String) -> String {
    return "hello, " + name
}
func length(_ s: String) -> Int {
    return s.count
}
func pick(_ s: String, _ n: Int) -> String {
    if n > 0 {
        return s + "!"
    }
    return s
}
func twice(_ s: String) -> String {
    return s + s
}
func id(_ s: String) -> String {
    return s
}
print(greet("world"))
print(length(greet("cfabric")))
print(pick("hi", 1))
print(pick("hi", 0))
print(twice("ab"))
var s = greet("x")
print(s)
s = greet("longer")
print(s.count)
print(s == "hello, longer")
var a = "a"
print(twice(twice(a)))
var one = "one"
var kept = id(one)
one = "two"
print(kept)
print(one)
print(id(greet("q")))
if greet("a") == "hello, a" {
    print("yes")
} else {
    print("no")
}
