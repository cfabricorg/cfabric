use CTypes;
use ProjectionConfig;

config param useBias: bool = true;
config param useResidual: bool = true;

// The bias is shared by all inputs. Each residual belongs to one output.
export proc project_residual(x: c_ptrConst(Feature), w: c_ptrConst(BatchWeight),
                             bias: c_ptrConst(real(32)), skip: c_ptrConst(real(32)),
                             y: c_ptr(real(32)), rows: int(32), cols: int(32), batch: int(32)) {
    forall row in 0..<rows {
        foreach t in 0..<batch {
            const sum = + reduce [i in 0..<cols]
                (readFeature(x[t*cols + i]) * readBatchWeight(w[row*cols + i]));
            if useBias && useResidual then
                y[t*rows + row] = sum + bias[row] + skip[t*rows + row];
            else if useBias then
                y[t*rows + row] = sum + bias[row];
            else if useResidual then
                y[t*rows + row] = sum + skip[t*rows + row];
            else
                y[t*rows + row] = sum;
        }
    }
}
