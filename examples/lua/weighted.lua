local function weighted(samples)
    local total = 0
    for i, sample in ipairs(samples) do
        total = total + i * sample
    end
    return total
end

local data = {3, 5, 7, 11}
print(weighted(data), weighted({1, 2}))
