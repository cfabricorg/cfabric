# primes.pl -- count primes up to $limit by trial division.
#
# CPU-bound, integer-only, and kept inside the miniperl subset so the very
# same file runs under both cfabric miniperl and stock perl:
#
#   ./cfabric examples/miniperl/primes.pl
#   perl       examples/miniperl/primes.pl
#
# Both print the same count, which makes it a direct timing comparison.
my $limit = 1000000;
my $count = 0;
my $n = 2;
while ($n <= $limit) {
    my $isprime = 1;
    my $d = 2;
    while ($d * $d <= $n) {
        if ($n % $d == 0) { $isprime = 0; $d = $n; }
        $d++;
    }
    if ($isprime == 1) { $count++; }
    $n++;
}
print $count. "\n";
print "\n";
