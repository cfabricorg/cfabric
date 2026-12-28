use CTypes;

export proc project(rows: int(32), cols: int(32),
                    const ref x: [0..<cols] real(32),
                    const ref w: [0..<rows, 0..<cols] real(32),
                    y: c_ptr(real(32))) {
    forall row in 0..<rows do
        y[row] = + reduce [i in 0..<cols] x[i] * w[row, i];
}
