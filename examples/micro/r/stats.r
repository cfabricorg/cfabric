sum_sq <- function(n) {
    acc <- 0
    for (i in 1:n) {
        acc <- acc + i * i
    }
    return(acc)
}

main <- function() {
    r <- sum_sq(10)
    print(r)
    return(0)
}
