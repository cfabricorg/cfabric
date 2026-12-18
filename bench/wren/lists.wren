var values = []
for (i in 1..1500000) {
  values.add(i * 2)
}
var total = 0
for (v in values) {
  total = total + v
}
var j = 0
while (j < values.count) {
  values[j] = values[j] + 1
  j = j + 1
}
for (v in values) {
  total = total + v
}
System.print(total)
System.print(values.count)
System.print(values[0])
System.print(values[values.count - 1])
