class EvenBox {
  construct new(n) {
    _n = n
  }
  value { _n }
}

class OddBox {
  construct new(n) {
    _n = n
  }
  value { _n + 1 }
}

var even = EvenBox.new(1)
var odd = OddBox.new(1)
var total = 0
for (i in 1..1500000) {
  var box = even
  if (i % 2 == 0) {
    box = odd
  }
  total = total + box.value
}
System.print(total)
