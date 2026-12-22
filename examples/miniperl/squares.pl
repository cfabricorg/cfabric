# Sum the first million squares with a running odd difference.
my $n = 0;
my $odd = 1;
my $square = 0;
my $sum = 0;
while ($n < 1_000_000) {
    $square += $odd;
    $odd += 2;
    $sum += $square;
    $n++;
}
print $sum;
print "\n";
