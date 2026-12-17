// Compare with extensions/readings.HC. Negative values mean no signal.
F64 Mean(F64 *samples, I64 size)
{
    I64 i, count = 0;
    F64 sum = 0.0;
    for (i = 0; i < size; i++) {
        if (samples[i] >= 0) {
            sum += samples[i];
            count++;
        }
    }
    if (count) return sum / count;
    return 0.0;
}

F64 batch[5] = {10.5, 12.0, -1.0, 9.5, 11.0};
"Mean of valid readings: %.2f\n", Mean(batch, sizeof(batch) / sizeof(F64));
