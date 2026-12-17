// Use the primes found so far as trial divisors.
auto Primes(I64 limit)
{
    auto primes = IntVecNew(4);
    for (auto n = 2; n <= limit; n++) {
        Bool prime = TRUE;
        for (auto divisor : primes) {
            if (divisor > n / divisor) break;
            if (n % divisor == 0) {
                prime = FALSE;
                break;
            }
        }
        if (prime) IntVecPush(primes, n);
    }
    return primes;
}

auto values = Primes(30);
"Primes:";
for (auto p : values) " %d", p;
'\n';
IntVecRelease(values);
