def run
  sum = 0.0
  i = 1
  while i <= 5_000_000
    sum += 1.0 / i
    i += 1
  end
  (sum * 1_000_000).to_i
end

puts run
