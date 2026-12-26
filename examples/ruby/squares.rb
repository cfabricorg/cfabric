def square(n)
  n * n
end

sum = 0
[1, 2, 3, 4, 5].each do |n|
  sum += square(n)
end

puts "Result: #{sum}"
