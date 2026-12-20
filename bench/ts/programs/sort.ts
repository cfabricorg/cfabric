function quickSort(data: number[], lo: number, hi: number): void {
    let i = lo;
    let j = hi;
    const pivot = data[(lo + hi) >> 1];
    while (i <= j) {
        while (data[i] < pivot) i++;
        while (data[j] > pivot) j--;
        if (i <= j) {
            const tmp = data[i];
            data[i] = data[j];
            data[j] = tmp;
            i++;
            j--;
        }
    }
    if (lo < j) quickSort(data, lo, j);
    if (i < hi) quickSort(data, i, hi);
}

const values: number[] = [];
let seed = 123456789;
for (let i = 0; i < 50000; i++) {
    seed = (seed * 48271) % 2147483647;
    values.push(seed);
}
quickSort(values, 0, values.length - 1);
console.log(values[0], values[(values.length / 2) | 0], values[values.length - 1]);
