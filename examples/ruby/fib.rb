def fib(n)
  return n if n < 2
  fib(n - 1) + fib(n - 2)
end

puts (0...10).map { |i| fib(i) }.join(" ")
