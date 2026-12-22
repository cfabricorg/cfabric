function sum(n: number): number {
    let s = 0;
    for (let i = 0; i < n; i++) {
        const p = { x: i, y: 1, z: i + 2 };
        s += p.x + p.y + p.z;
    }
    return s;
}
console.log(sum(3000000));
