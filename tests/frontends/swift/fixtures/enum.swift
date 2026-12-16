enum Color { case red, green, blue }
func code(_ c: Color) -> Int {
    switch c {
    case .red:
        return 1
    case .green:
        return 2
    default:
        return 3
    }
}
let c: Color = Color.green
let d: Color = .blue
print(code(c) + code(.blue) + code(d) + code(.red))
