use CTypes;

// Read columns of a cols-by-rows source and write contiguous output rows.
export proc transpose(x: c_ptrConst(real(32)), y: c_ptr(real(32)),
                      rows: int(32), cols: int(32)) {
    forall (i, j) in {0..<rows, 0..<cols} do
        y[i*cols+j] = x[j*rows+i];
}
