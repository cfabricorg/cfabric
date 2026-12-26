local total = 0
for row = 0, 399 do
    local cy = row / 200 - 1
    for col = 0, 599 do
        local cx = col / 200 - 2
        local x, y = 0.0, 0.0
        local n = 0
        while n < 100 and x*x + y*y <= 4 do
            x, y = x*x - y*y + cx, 2*x*y + cy
            n = n + 1
        end
        total = total + n
    end
end
print(total)
