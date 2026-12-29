use CTypes;
use ProjectionConfig;
use Activations;

// invRms holds one normalization factor per token. On the GPU each
// accumulator stays private through the activation and residual add.
export proc project_stages(x: c_ptrConst(Feature), w: c_ptrConst(BatchWeight),
                           invRms: c_ptrConst(real(32)), skip: c_ptrConst(real(32)),
                           y: c_ptr(real(32)), rows: int(32), cols: int(32), batch: int(32)) {
    forall row in 0..<rows do
        foreach t in 0..<batch do
            y[t*rows+row] = + reduce [i in 0..<cols]
                (readFeature(x[t*cols+i]) * readBatchWeight(w[row*cols+i]));

    forall r in 0..<rows do
        foreach b in 0..<batch do
            y[b*rows+r] = y[b*rows+r] * invRms[b];

    forall r in 0..<rows do
        foreach b in 0..<batch do
            y[b*rows+r] = activate(y[b*rows+r]);

    forall r in 0..<rows do
        foreach b in 0..<batch do
            y[b*rows+r] = y[b*rows+r] + skip[b*rows+r];
}
