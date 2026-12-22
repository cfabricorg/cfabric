class Point {
    x: number;
    y: number;
    constructor(x: number, y: number) {
        this.x = x;
        this.y = y;
    }
    norm2(): number {
        return this.x * this.x + this.y * this.y;
    }
}
function sum(n: number): number {
    let s = 0;
    for (let i = 0; i < n; i++) {
        const p = new Point(i, 1);
        s += p.norm2();
    }
    return s;
}
console.log(sum(2000000));
