package main

func sum_sq(n int64) int64 {
    acc := 0
    for i := 1; i <= n; i++ {
        acc += i * i
    }
    return acc
}

func main() int32 {
    r := sum_sq(10)
    fmt.Println(r)
    return 0
}
