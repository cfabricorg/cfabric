def run
  labels = (1..50_000).map { |i| "item-#{i}" }
  labels.join(",").length
end

puts run
