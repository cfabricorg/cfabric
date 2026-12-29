use GPU;
use CTypes;

config param width = 64;

// Subtract each block's first element, including in the partial tail.
export proc delta(x: c_ptrConst(real(32)), y: c_ptr(real(32)), n: int(32)) {
    @gpu.blockSize(width)
    foreach i in 0..<n {
        const tile = createSharedArray(real(32), width);
        tile[i % width] = x[i];
        syncThreads();
        y[i] = tile[i % width] - tile[0];
    }
}
