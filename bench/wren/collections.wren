var values = []
for (i in 1..1000000) {
  values.add(i)
}
var total = 0
for (v in values) {
  total = total + v
}
var map = {}
for (i in 1..100000) {
  map[i] = i % 97
}
var keyed = 0
for (i in 1..100000) {
  keyed = keyed + map[i]
}
var filtered = values.where {|x| x % 3 == 0 }.map {|x| x % 1000 }.toList
System.print(total)
System.print(keyed)
System.print(filtered.count)
