var make = Fn.new {|k|
  var n = 0
  return Fn.new {|x|
    n = n + 1
    return x + k + n
  }
}
var adders = [make.call(1), make.call(2), make.call(3), make.call(4)]
var acc = 0
for (i in 1..1500000) {
  var idx = i % 4
  acc = acc + adders[idx].call(i)
}
System.print(acc)
