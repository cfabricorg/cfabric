# Count whole lines, keeping blank lines and a final unterminated line.
my %counts;
my $total = 0;
while (<STDIN>) {
    chomp;
    $counts{$_}++;
    $total++;
}
for my $line (sort keys %counts) {
    print $line, " ", $counts{$line}, "\n";
}
print STDERR "Lines read: ", $total, "\n";
