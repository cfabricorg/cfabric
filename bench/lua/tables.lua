local t = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16}
for pass = 1, 500000 do
    for i = 1, #t do
        t[i] = t[i] * 0.875 + pass * i
    end
end
local sum = 0
for i = 1, #t do sum = sum + t[i] end
print(math.floor(sum))
