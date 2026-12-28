use CTypes;
use ProjectionConfig;

// Matrix of inner products. Each output is independent and contiguous by row.
export proc project_batch(x: c_ptrConst(Feature), w: c_ptrConst(BatchWeight),
                          y: c_ptr(real(32)), rows: int(32), cols: int(32), batch: int(32)) {
    forall row in 0..<rows {
        foreach t in 0..<batch {
            y[t*rows + row] = + reduce [i in 0..<cols]
                (readFeature(x[t*cols + i]) * readBatchWeight(w[row*cols + i]));
        }
    }
}
