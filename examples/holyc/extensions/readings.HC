// Only the first size entries are live. Negative readings mean no signal.
class Samples {
    I64 size;
    F32 entries[8];
};

auto Mean(Samples *samples)
{
    auto sum = 0.0, count = 0;
    for (auto value : samples) {
        if (value < 0) continue;
        sum += value;
        count++;
    }
    if (count) return sum / count;
    return 0.0;
}

Samples batch = {5, {10.5, 12.0, -1.0, 9.5, 11.0}};
"Mean of valid readings: %.2f\n", Mean(&batch);
