function fib(n: number): number {
    if (n < 2) return n;
    return fib(n - 1) + fib(n - 2);
}
function greet(name: string): string {
    return "hello " + name;
}
console.log(greet("cfabric"));
console.log(fib(8));
