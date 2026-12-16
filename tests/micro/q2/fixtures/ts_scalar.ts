function compute(): number {
    let total: number = 0;
    let i: number = 1;
    while (i <= 20) {
        total = total + i * i;
        i = i + 1;
    }
    return total;
}
console.log(compute());
