-- Two changing arguments keep this recursion outside the one-key memo cache.
local function walk(depth, value)
    if depth <= 0 then return value * value end
    return walk(depth - 1, value + 1) + walk(depth - 1, value - 1)
end
print(walk(21, 1))
