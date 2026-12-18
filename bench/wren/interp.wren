class Label {
  construct new(n) { _n = n }
  toString { "t%(_n)" }
}

var total = 0
for (i in 1..75000) {
  var label = Label.new(i)
  var s = "item %(i): %(label)"
  total = total + s.count
}
System.print(total)
