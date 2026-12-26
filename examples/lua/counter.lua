local total = 0
local function add(delta)
    total = total + delta
    return total
end

print(add(2), add(3), total)
