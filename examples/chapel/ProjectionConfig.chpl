module ProjectionConfig {
    param FP32 = 0;
    param FP16 = 1;
    param BF16 = 2;

    // Preserve the original pointer types when the caller omits -sweightFormat.
    param defaultFormat = -1;
    config param inputFormat: int = FP32;
    config param weightFormat: int = defaultFormat;

    type Feature = if inputFormat == FP32 then real(32) else uint(16);
    type BatchWeight = if weightFormat == FP32 then real(32) else uint(16);
    type Weight = if weightFormat == defaultFormat then real(32) else BatchWeight;

    extern proc __builtin_cfabric_bf16(bits: uint(16)): real(32);
    extern proc __builtin_cfabric_fp16(bits: uint(16)): real(32);

    inline proc readFeature(x: Feature): real(32) {
        if inputFormat == FP32 then return x;
        else if inputFormat == FP16 then return __builtin_cfabric_fp16(x);
        else if inputFormat == BF16 then return __builtin_cfabric_bf16(x);
    }

    inline proc readBatchWeight(w: BatchWeight): real(32) {
        if weightFormat == FP32 then return w;
        else if weightFormat == FP16 then return __builtin_cfabric_fp16(w);
        else if weightFormat == BF16 || weightFormat == defaultFormat then
            return __builtin_cfabric_bf16(w);
    }

    inline proc readWeight(w: Weight): real(32) {
        if weightFormat == defaultFormat then return w;
        else return readBatchWeight(w);
    }
}
