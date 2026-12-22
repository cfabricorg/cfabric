# Euclid's algorithm, applied to a list of sample periods.
sub gcd {
    my ($a, $b) = @_;
    while ($b) {
        my $r = $a % $b;
        $a = $b;
        $b = $r;
    }
    return $a;
}

my @periods;
push @periods, 252;
push @periods, 105;
push @periods, 84;

my $period = 0;
for my $p (@periods) {
    $period = gcd($period, $p);
}
print "common period = ";
print $period;
print "\n";
