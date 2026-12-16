func classify(_ n: Int) -> Int {
    switch n {
    case 0:
        return 100
    case 1, 2:
        return 200
    case -1:
        return 300
    default:
        return 400
    }
}
print(classify(0) + classify(2) + classify(-1) + classify(9))
