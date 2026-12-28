use CTypes;
export proc project(x: c_ptrConst(real(32)), w: c_ptrConst(real(32)),
                    y: c_ptr(real(32)), rows: int(32), cols: int(32)) {
    forall row in 0..<rows {
        const base = row * cols;
        y[row] = + reduce [i in 0..<cols] (x[i] * w[base + i]);
    }
}
