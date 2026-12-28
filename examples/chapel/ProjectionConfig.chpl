module ProjectionConfig {
    param FP32 = 0;
    param FP16 = 1;
    param BF16 = 2;

    // Preserve the original pointer types when the caller omits -sweightFormat.
    param defaultFormat = -1;
    config param inputFormat: int = FP32;
    config param weightFormat: int = defaultFormat;

    param vectorFormat = if weightFormat == defaultFormat then FP32 else weightFormat;
    param batchFormat = if weightFormat == defaultFormat then BF16 else weightFormat;
    type Feature = if inputFormat == FP32 then real(32) else uint(16);
    type Weight = if vectorFormat == FP32 then real(32) else uint(16);
    type BatchWeight = if batchFormat == FP32 then real(32) else uint(16);

    extern proc __builtin_cfabric_bf16(bits: uint(16)): real(32);
    extern proc __builtin_cfabric_fp16(bits: uint(16)): real(32);

    inline proc decode(type T, param format: int, value: T): real(32) {
        if format == FP32 then return value;
        else if format == FP16 then return __builtin_cfabric_fp16(value);
        else if format == BF16 then return __builtin_cfabric_bf16(value);
    }

    inline proc readFeature(x: Feature): real(32) do return decode(Feature, inputFormat, x);
    inline proc readWeight(w: Weight): real(32) do return decode(Weight, vectorFormat, w);
    inline proc readBatchWeight(w: BatchWeight): real(32) do return decode(BatchWeight, batchFormat, w);
}
