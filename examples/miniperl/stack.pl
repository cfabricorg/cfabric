# Convert a decimal number to binary by reversing the remainders.
my @bits;
my $n = 42;
while ($n > 0) {
    push @bits, $n % 2;
    $n = int($n / 2);
}
while (@bits) {
    my $bit = pop @bits;
    print $bit;
}
print "\n";
