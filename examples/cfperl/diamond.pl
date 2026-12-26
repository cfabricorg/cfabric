# diamond.pl -- a centered diamond made of stars and dots.
# Uses absolute value via a nested if and two-dimensional distance test.
my $n = 11;
my $r = 0;
while ($r < $n) {
    my $c = 0;
    my $line = "";
    my $mid = ($n - 1) / 2;
    my $d = $r - $mid;
    if ($d < 0) { $d = -$d; }
    while ($c < $n) {
        my $e = $c - $mid;
        if ($e < 0) { $e = -$e; }
        if ($e + $d <= $mid) { $line .= "*"; }
        else { $line .= "."; }
        $c++;
    }
    print $line;
    print "\n";
    $r++;
}
