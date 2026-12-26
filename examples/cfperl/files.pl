# List the line and byte counts of Perl scripts in a directory.
my $path = scalar @ARGV ? shift @ARGV : ".";
opendir my $dir, $path or die "Cannot open directory\n";
my @scripts;
while (my $name = readdir($dir)) {
    if ($name =~ /\.pl$/) { push @scripts, $name; }
}
closedir $dir;

my $total = 0;
for my $name (sort @scripts) {
    my $file = $path . "/" . $name;
    if (!-f $file) { next; }
    open my $input, "<", $file or die "Cannot open script\n";
    my $lines = 0;
    my $bytes = 0;
    while (my $line = <$input>) {
        $lines++;
        $bytes += length($line);
    }
    close $input;
    print $name, " ", $lines, " ", $bytes, "\n";
    $total += $bytes;
}
print STDERR "Bytes read: ", $total, "\n";
