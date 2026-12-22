# Pipe text into this program. Only the numbered lines go to stdout.
my $count = 0;
while (<STDIN>) {
    $count++;
    print $count, ": ", $_;
}
print STDERR "Lines read: ", $count, "\n";
