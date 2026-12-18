class Item {
  construct new(v) {
    _v = v
  }
  value { _v }
  toString { "item" }
}

var total = 0
var s = ""
for (i in 1..400000) {
  var item = Item.new(i)
  s = "a" + "b"
  total = total + item.value
}
System.print(total)
