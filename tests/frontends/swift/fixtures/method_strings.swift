struct Formatter {
    var bias: Int
    func decorate(_ s: String) -> String {
        if self.bias > 0 { return "[" + s + "]" }
        return s
    }
    mutating func bumpAndTag(_ n: Int, _ tag: String) -> String {
        self.bias = self.bias + n
        return tag + ":" + String(self.bias)
    }
}
class Label {
    var x: Int
    init(_ x: Int, _ s: String) { self.x = x + s.count }
    func tag(_ s: String) -> String { return s + "#" + String(self.x) }
}
enum Mode {
    case off
    case on
    func wrap(_ s: String) -> String {
        switch self {
        case .off: return s
        case .on: return "(" + s + ")"
        }
    }
    mutating func flip(_ s: String) -> String {
        switch self {
        case .off: self = .on; return s + "1"
        case .on: self = .off; return s + "0"
        }
    }
}
protocol P {
    func wrap(_ s: String) -> String
    func twice(_ s: String) -> String
}
extension P {
    func twice(_ s: String) -> String { return self.wrap(s) + self.wrap(s) }
}
struct S: P {
    func wrap(_ s: String) -> String { return "W" + s }
}
struct EmptyP: P {
    func wrap(_ s: String) -> String { return "E" + s }
}
var f = Formatter(bias: 2)
print(f.decorate("hi"))
print(f.bumpAndTag(3, "n"))
print(f.bias)
let l = Label(5, "ab")
print(l.tag("id"))
print(l.tag(l.tag("x")))
var m = Mode.on
print(m.wrap("z"))
print(m.flip("z"))
print(m.wrap("z"))
let p: P = S()
print(p.wrap("a"))
print(p.wrap(p.wrap("b")))
print(p.twice("c"))
print(S().twice("d"))
let pe: P = EmptyP()
print(pe.twice("e"))
