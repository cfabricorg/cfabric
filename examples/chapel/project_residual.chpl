use CTypes;

extern proc __builtin_cfabric_bf16(bits: uint(16)): real(32);

// The bias is shared by all inputs. Each residual belongs to one output.
export proc project_residual(x: c_ptrConst(real(32)), w: c_ptrConst(uint(16)),
                             bias: c_ptrConst(real(32)), skip: c_ptrConst(real(32)),
                             y: c_ptr(real(32)), rows: int(32), cols: int(32), batch: int(32)) {
    forall row in 0..<rows {
        foreach t in 0..<batch {
            const sum = + reduce [i in 0..<cols]
                (x[t*cols + i] * __builtin_cfabric_bf16(w[row*cols + i]));
            y[t*rows + row] = sum + bias[row] + skip[t*rows + row];
        }
    }
}
