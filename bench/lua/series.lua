local sum = 0.0
for i = 1, 12000000 do
    sum = sum + 1.0 / i
end
print(math.floor(sum * 1000000000))
