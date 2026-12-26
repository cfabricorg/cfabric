def steps(n)
  count = 0
  while n > 1
    if n % 2 == 0
      n = n / 2
    else
      n = 3 * n + 1
    end
    count += 1
  end
  count
end

def run
  best = 0
  (1..50_000).each do |i|
    n = steps(i)
    best = n if n > best
  end
  best
end

puts run
