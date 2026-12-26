# Pascal's triangle modulo two gives a Sierpinski triangle.
# A binomial coefficient is odd when every set bit of k is also set in n.
sub odd {
    my ($n, $k) = @_;
    while ($k > 0) {
        if ($k % 2 > $n % 2) { return 0; }
        $n = int($n / 2);
        $k = int($k / 2);
    }
    return 1;
}

sub distance {
    my ($a, $b) = @_;
    if ($a < $b) { return $b - $a; }
    return $a - $b;
}

# Draw a checkerboard diamond beside the triangle, one row at a time.
my $mid = 7;
my $row = 0;
while ($row <= 2 * $mid) {
    my $line = "";
    my $col = 0;
    while ($col <= 2 * $mid) {
        if (distance($col, $mid) + distance($row, $mid) > $mid) {
            $line .= " ";
        } elsif (($col + $row) % 2) {
            $line .= "#";
        } else {
            $line .= ".";
        }
        $col++;
    }
    $line .= "   ";
    $col = 0;
    while ($col <= $row) {
        if (odd($row, $col)) { $line .= "**"; }
        else { $line .= "  "; }
        $col++;
    }
    print $line, "\n";
    $row++;
}
