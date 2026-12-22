# List the current directory in filesystem order, including . and ..
opendir my $dir, "." or die "Cannot open current directory\n";
while (my $name = readdir($dir)) {
    print $name, "\n";
}
closedir $dir;
