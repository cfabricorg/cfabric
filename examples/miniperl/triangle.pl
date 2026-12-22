# triangle.pl -- a centered triangle grown row by row.
# Uses only the miniperl subset: scalars, comparisons, while, concatenation.
my $row = 0;
while ($row < 9) {
    my $col = 0;
    my $line = "";
    while ($col < 17) {
        my $d = $col - 8;
        if ($d < 0) { $d = -$d; }
        if ($d <= $row) { $line .= "#"; }
        else { $line .= " "; }
        $col++;
    }
    print $line;
    print "\n";
    $row++;
}
