struct Point { var x: Int; var y: Int }
enum Color { case red, green, blue }
enum Shape { case none; case circle(Int); case rect(Int, Int); case box(x: Int, y: Int) }
let p = Point(x: 3, y: 4)
let col = Color.green
let s1: Shape = .circle(4)
let s2: Shape = .rect(5, 6)
let s3: Shape = .box(x: 1, y: 2)
let s4: Shape = .none
let o: Int? = 5
let n: Int? = nil
let t = (1, (2, 3))
print(p)
print(col)
print(s1)
print(s2)
print(s3)
print(s4)
print(o)
print(n)
print(t)
print(p.x, col)
