# The first command inherits stdout. Backticks capture the second command.
if (system("echo direct") != 0) { die "Command failed\n"; }
my $out = `printf captured`;
if ($? != 0) { die "Capture failed\n"; }
print "Captured: ", $out, "\n";
