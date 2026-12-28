use CTypes;

extern proc __builtin_cfabric_fp16(bits: uint(16)): real(32);

export proc project(x: c_ptrConst(real(32)), w: c_ptrConst(uint(16)),
                    y: c_ptr(real(32)), rows: int(32), cols: int(32)) {
    forall row in 0..<rows {
        const base = row * cols;
        y[row] = + reduce [i in 0..<cols] (x[i] * __builtin_cfabric_fp16(w[base + i]));
    }
}
