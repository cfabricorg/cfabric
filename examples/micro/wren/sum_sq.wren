// MicroWren numeric kernel: sum of squares from 1 through 10.
// Runs natively and stays inside the synthesizable scalar HLS subset.
class Accumulator {
  construct new() { _sum = 0 }
  add(x) { _sum = _sum + x }
  value { _sum }
}

var acc = Accumulator.new()
for (i in 1..10) acc.add(i * i)
System.print(acc.value)
