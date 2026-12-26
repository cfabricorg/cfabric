# sierpinski.pl -- a Sierpinski triangle from binomial coefficient parity.
# Demonstrates subroutines, recursion-free calls, and integer division.
sub odd {
    my ($n, $k) = @_;
    while ($k > 0 && $n > 0) {
        if (($n % 2) < ($k % 2)) { return 0; }
        $n = $n / 2;
        $k = $k / 2;
    }
    return 1;
}
my $n = 16;
my $r = 0;
while ($r < $n) {
    my $c = 0;
    my $line = "";
    while ($c <= $r) {
        my $o = odd($r, $c);
        if ($o == 1) { $line .= "**"; }
        else { $line .= "  "; }
        $c++;
    }
    print $line;
    print "\n";
    $r++;
}
