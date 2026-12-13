function sum_sq(n) {
    let acc = 0;
    for (let i = 1; i <= n; i++) {
        acc += i * i;
    }
    return acc;
}

function main() {
    let r = sum_sq(10);
    console.log(r);
    return 0;
}
