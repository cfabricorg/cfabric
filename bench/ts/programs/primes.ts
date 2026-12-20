function sieve(limit: number): number {
    const composite: boolean[] = [];
    for (let i = 0; i <= limit; i++) composite.push(false);
    let count = 0;
    for (let i = 2; i <= limit; i++) {
        if (!composite[i]) {
            count++;
            if (i * i <= limit) {
                for (let j = i * i; j <= limit; j += i) composite[j] = true;
            }
        }
    }
    return count;
}

console.log(sieve(300000));
