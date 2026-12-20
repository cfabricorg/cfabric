function hash(rounds: number): bigint {
    let state = 0x9e3779b97f4a7c15n;
    let acc = 0n;
    const mask = (1n << 64n) - 1n;
    for (let i = 0; i < rounds; i++) {
        state = (state * 6364136223846793005n + 1442695040888963407n) & mask;
        acc ^= state;
        acc = ((acc << 7n) | (acc >> 57n)) & mask;
    }
    return acc & mask;
}

console.log(hash(20000).toString(16));
