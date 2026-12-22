# checker.pl -- an alternating checkerboard.
# Uses nested while loops and the parity of row + column.
my $n = 9;
my $r = 0;
while ($r < $n) {
    my $c = 0;
    my $line = "";
    while ($c < $n) {
        my $s = $r + $c;
        if ($s % 2 == 0) { $line .= "##"; }
        else { $line .= "  "; }
        $c++;
    }
    print $line;
    print "\n";
    $r++;
}
