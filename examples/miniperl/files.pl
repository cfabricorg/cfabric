# Run from the repository root to count the lines in this example.
open my $input, "<", "examples/miniperl/files.pl" or die "Cannot open files.pl\n";
my $lines = 0;
my $bytes = 0;
while (my $line = <$input>) {
    $lines++;
    $bytes += length($line);
}
close $input;
print "Lines: ", $lines, "\n";
print STDERR "Bytes read: ", $bytes, "\n";
