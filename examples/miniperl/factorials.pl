# A miniperl subset demo: factorials of an array, summed.
sub fact {
    my ($n) = @_;
    if ($n < 2) { return 1; }
    return $n * fact($n - 1);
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

print "factorials sum to ";
print $total;
print "\n";
