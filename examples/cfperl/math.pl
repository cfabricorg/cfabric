# These integer exercises also run on the small console targets.
sub fact {
    my ($n) = @_;
    if ($n < 2) { return 1; }
    return $n * fact($n - 1);
}

sub gcd {
    my ($a, $b) = @_;
    while ($b) {
        my $r = $a % $b;
        $a = $b;
        $b = $r;
    }
    return $a;
}

my @nums;
push @nums, 3;
push @nums, 4;
push @nums, 5;
push @nums, 6;
my $total = 0;
for my $n (@nums) {
    $total += fact($n);
}
print "factorials sum to ", $total, "\n";

my @periods;
push @periods, 252;
push @periods, 105;
push @periods, 84;
my $period = 0;
for my $p (@periods) {
    $period = gcd($period, $p);
}
print "common period = ", $period, "\n";

# Print two periods in binary by reversing the remainders.
my @bits;
my $span = 2 * $period;
while ($span > 0) {
    push @bits, $span % 2;
    $span = int($span / 2);
}
print "two periods in binary = ";
while (@bits) {
    my $bit = pop @bits;
    print $bit;
}
print "\n";
