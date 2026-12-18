var text = "the quick brown fox jumps over the lazy dog"
var total = 0
for (i in 1..50000) {
  if (text.contains("quick")) total = total + text.count
  if (text.startsWith("the")) total = total + 1
  if (text.endsWith("dog")) total = total + 2
  total = total + (-i).abs
  total = total + (i / 2).floor
  total = total + (i / 2).ceil
  total = total + (i / 3).round
  total = total + (-i).truncate
  if (i.isInteger) total = total + 1
  total = total + text.toString.count
}
System.print(total)
