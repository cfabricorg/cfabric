use CTypes;
use ProjectionConfig;

config type ColumnCount = int(32);
config param fixedCols: int = 0;

export proc project(x: c_ptrConst(Feature), w: c_ptrConst(Weight),
                    y: c_ptr(real(32)), rows: int(32), cols: ColumnCount) {
    forall row in 0..<rows {
        const base = row * cols;
        y[row] = + reduce [i in 0..<(if fixedCols > 0 then fixedCols else cols)]
            (readFeature(x[i]) * readWeight(w[base + i]));
    }
}
