// Inspect the exported bodies with --emit-only --netlist --size-report.
// Parameters keep the scalar examples from folding to constants.
export function add(a: number, b: number): number {
    return a + b;
}

export function less(a: number, b: number): boolean {
    return a < b;
}

export function equal(a: number, b: number): boolean {
    return a === b;
}

export function truth(x: number): number {
    if (x) return 1;
    return 0;
}

export function choice(a: number, b: number): number {
    return a < b ? a : b;
}

export function branch(a: number, b: number): number {
    if (a < b) return a;
    return b;
}

export function sumWhile(n: number): number {
    let s = 0;
    let i = 0;
    while (i < n) {
        s += i;
        i++;
    }
    return s;
}

export function sumFor(n: number): number {
    let s = 0;
    for (let i = 0; i < n; i++) s += i;
    return s;
}

export function identity(s: string): string {
    return s;
}

export function textLength(s: string): number {
    return s.length;
}

export function field(o: any): number {
    return o.x;
}

export function element(a: number[], i: number): number {
    return a[i];
}

export function plus(a: any, b: any): any {
    return a + b;
}

export function sumArray(a: number[], n: number): number {
    let s = 0;
    for (let i = 0; i < n; i++) {
        const item: number = a[i];
        s += item;
    }
    return s;
}

export function sumClosure(n: number): number {
    // Deliberately unused. This closure captures none of n, s or i.
    const f = () => 1;
    let s = 0;
    for (let i = 0; i < n; i++) s += i;
    return s;
}

export function sumDynamic(a: number[]): number {
    let s = 0;
    for (let i = 0; i < a.length; i++) s += a[i];
    return s;
}
