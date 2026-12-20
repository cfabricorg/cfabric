function mandelbrot(width: number, height: number, maxIter: number): number {
    let sum = 0;
    for (let y = 0; y < height; y++) {
        const ci = 2.0 * y / height - 1.0;
        for (let x = 0; x < width; x++) {
            const cr = 2.5 * x / width - 2.0;
            let zr = 0;
            let zi = 0;
            let iter = 0;
            while (iter < maxIter && zr * zr + zi * zi <= 4.0) {
                const next = zr * zr - zi * zi + cr;
                zi = 2.0 * zr * zi + ci;
                zr = next;
                iter++;
            }
            sum += iter;
        }
    }
    return sum;
}

console.log(mandelbrot(640, 480, 128));
