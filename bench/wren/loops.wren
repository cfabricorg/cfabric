var acc = 0
for (i in 1..4000000) {
  acc = (acc + i * 3) % 1000000007
}
System.print(acc)
