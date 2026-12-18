var count = 3000000
var fiber = Fiber.new {
  for (i in 1..count) {
    Fiber.yield(i)
  }
}
var total = 0
var next = fiber.call()
while (next != null) {
  total = total + next
  next = fiber.call()
}
System.print(total)
