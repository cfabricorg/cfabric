class Base {
  construct new(v) {
    _v = v
  }
  v { _v }
  v=(x) {
    _v = x
    return _v
  }
  label { "base" }
  score { _v }
  +(other) {
    return Base.new(_v + other.v)
  }
}

class Child is Base {
  construct new(v) {
    super(v)
    _w = v * 2
  }
  w { _w }
  label { super.label + "-child" }
  score { super.score + _w }
}

var b = Base.new(2)
var c = Child.new(3)
var total = 0
for (i in 1..500000) {
  b.v = i
  c.v = i
  var s = b + c
  total = total + s.v
  if (c.label == "base-child") {
    total = total + c.score
  }
}
System.print(total)
System.print(b.v)
System.print(c.score)
