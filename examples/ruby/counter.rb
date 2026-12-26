class Counter
  def initialize(start)
    @value = start
  end

  def add(amount)
    @value += amount
  end

  def value
    @value
  end
end

settings = {start: 10, label: "Total"}
counter = Counter.new(settings[:start])
deltas = (1..4).map { |i| i * 2 }
deltas.each { |amount| counter.add(amount) }
puts "Added #{deltas.join(", ")}"
puts "#{settings[:label]}: #{counter.value}"
