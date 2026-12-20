// Bun runtime host for codegen.ts. This mirrors bench/ts/codegen.c so the
// same probes can be timed under Bun's JIT, `bun --compile`, and `--aot`.
import {
    branch,
    choice,
    sumArray,
    sumClosure,
    sumDynamic,
    sumFor,
    sumWhile,
    textLength,
    truth,
} from "./codegen.ts";

enum Limits {
    N = 100000,
    SAMPLES = 9,
}

type Probe = () => number;

const samples: number[] = [];

function measure(name: string, units: number, expected: number, probe: Probe): void {
    samples.length = 0;
    for (let round = 0; round <= Limits.SAMPLES; round++) {
        const start = Bun.nanoseconds();
        const result = probe();
        const elapsed = Bun.nanoseconds() - start;
        if (result !== expected) {
            throw new Error(`${name} returned ${result}, expected ${expected}`);
        }
        if (round > 0) samples.push(elapsed / units);
    }
    samples.sort((a, b) => a - b);
    const median = samples[Math.floor(Limits.SAMPLES / 2)];
    console.log(`${name.padEnd(12)} ${median.toFixed(2).padStart(8)} ns`);
}

const array: number[] = [];
for (let i = 0; i < Limits.N; i++) array.push(i);

const text = "X\0🍕";
if (text.length !== 4 || textLength(text) !== 4) throw new Error("textLength check failed");
if (truth(Number.NaN) !== 0 || truth(-0) !== 0 || truth(-Infinity) !== 1) {
    throw new Error("truth check failed");
}
if (choice(Number.NaN, 1) !== 1 || !Object.is(choice(0, -0), -0)) {
    throw new Error("choice check failed");
}
if (sumFor(Number.NaN) !== 0 || sumFor(3.2) !== 6) throw new Error("sumFor check failed");

const sum = (Limits.N * (Limits.N - 1)) / 2;
const n = Limits.N;

console.log("Median per call");
measure("choice", n, sum, () => {
    let result = 0;
    for (let i = 0; i < n; i++) result += choice(i, i + 1);
    return result;
});
measure("branch", n, sum, () => {
    let result = 0;
    for (let i = 0; i < n; i++) result += branch(i, i + 1);
    return result;
});
measure("truth", n, n - 1, () => {
    let result = 0;
    for (let i = 0; i < n; i++) result += truth(i);
    return result;
});
measure("textLength", n, 4 * n, () => {
    let result = 0;
    for (let i = 0; i < n; i++) result += textLength(text);
    return result;
});

console.log("Median per iteration");
measure("sumFor", 16 * n, 16 * sum, () => {
    let result = 0;
    for (let i = 0; i < 16; i++) result += sumFor(n);
    return result;
});
measure("sumWhile", 16 * n, 16 * sum, () => {
    let result = 0;
    for (let i = 0; i < 16; i++) result += sumWhile(n);
    return result;
});
measure("sumClosure", n, sum, () => sumClosure(n));
measure("sumArray", n, sum, () => sumArray(array, n));
measure("sumDynamic", n, sum, () => sumDynamic(array));
