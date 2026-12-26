def run
  values = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16]
  sum = 0
  250_000.times do |i|
    values.each do |n|
      sum += (n + i) * n
    end
  end
  sum
end

puts run
