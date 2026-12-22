function field(o: any): any {
    return o.x;
}
function sum(n: number): number {
    const o = {x: 2};
    let s = 0;
    for (let i = 0; i < n; i++) {
        s += field(o);
    }
    return s;
}
console.log(sum(4000000));
