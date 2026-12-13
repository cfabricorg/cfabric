local function sum_sq(n)
    local acc = 0
    for i = 1, n do
        acc = acc + i * i
    end
    return acc
end

function main()
    print(sum_sq(10))
    return 0
end
