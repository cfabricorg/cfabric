function sum_sq(n)
    acc = 0
    for i in 1:n
        acc += i * i
    end
    return acc
end

function main()
    println(sum_sq(10))
    return 0
end
