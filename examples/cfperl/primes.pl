# Count primes by trial division and sum the squares up to the same limit.
# Each square differs from the previous one by the next odd number.
my $limit = 1_000_000;
my $count = 0;
my $n = 2;
my $square = 1;
my $sum = 1;
my $odd = 3;
while ($n <= $limit) {
    $square += $odd;
    $odd += 2;
    $sum += $square;

    my $isprime = 1;
    my $d = 2;
    while ($d * $d <= $n) {
        if ($n % $d == 0) { $isprime = 0; last; }
        $d++;
    }
    if ($isprime == 1) { $count++; }
    $n++;
}
print "Primes: ", $count, "\nSum of squares: ", $sum, "\n";
