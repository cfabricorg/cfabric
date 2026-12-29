use CTypes;

// CFabric reads these choices only when --gpu-tune is requested.
// The default build uses 128 threads and one row per thread.
@tune(64, 128, 256)
config param threads = 128;
@tune(1, 2, 4)
config param rowsPerThread = 1;

export proc project(x: c_ptrConst(real(32)), w: c_ptrConst(real(32)),
                    y: c_ptr(real(32)), rows: int(32), cols: int(32)) {
    @gpu.blockSize(threads)
    @gpu.itersPerThread(rowsPerThread)
    forall row in 0..<rows do
        y[row] = + reduce [i in 0..<cols] (x[i] * w[row*cols+i]);
}
