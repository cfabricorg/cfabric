# Count occurrences, then print the keys in a predictable order.
my @words = ("pear", "apple", "pear", "plum", "apple", "pear");
my %counts;
for my $word (@words) {
    $counts{$word}++;
}
for my $key (sort keys %counts) {
    print $key, " ", $counts{$key}, "\n";
}
