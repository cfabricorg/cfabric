#!/usr/bin/env perl
use threads;

# Run from the repository root. All command strings are constant.
my $usage = 'usage: grep.pl [-j N] [-n] [-c] [-l] [-q] [-v] [-i | -F] [--hidden] [--tracked | --no-ignore] [--path-regex RE] [--files | PATTERN] [PATH]';
my $jobs = 0;
my $numbers = 0;
my $count = 0;
my $list = 0;
my $quiet = 0;
my $invert = 0;
my $fold = 0;
my $fixed = 0;
my $hidden = 0;
my $tracked = 0;
my $all = 0;
my $files_only = 0;
my $filter = "";
while (scalar @ARGV) {
    my $opt = $ARGV[0];
    if ($opt eq "--") { shift @ARGV; last; }
    if ($opt !~ /^-/) { last; }
    shift @ARGV;
    if ($opt eq "-j") { $jobs = shift @ARGV; next; }
    if ($opt eq "-n") { $numbers = 1; }
    elsif ($opt eq "-c") { $count = 1; }
    elsif ($opt eq "-l") { $list = 1; }
    elsif ($opt eq "-q") { $quiet = 1; }
    elsif ($opt eq "-v") { $invert = 1; }
    elsif ($opt eq "-i") { $fold = 1; }
    elsif ($opt eq "-F") { $fixed = 1; }
    elsif ($opt eq "--hidden") { $hidden = 1; }
    elsif ($opt eq "--tracked") { $tracked = 1; }
    elsif ($opt eq "--no-ignore") { $all = 1; }
    elsif ($opt eq "--files") { $files_only = 1; }
    elsif ($opt eq "--path-regex") { $filter = shift @ARGV; }
    elsif ($opt eq "--help") { print $usage, "\n"; exit 0; }
    else { print STDERR $usage, "\n"; exit 2; }
}
my $pattern = $files_only ? "" : shift @ARGV;
my $root = scalar @ARGV ? shift @ARGV : ".";
if (!defined($jobs) || $jobs !~ /^[0-9]+$/ || $jobs > 32 ||
    !defined($pattern) || !defined($filter) || scalar @ARGV ||
    ($tracked && $all) || ($fold && $fixed)) {
    print STDERR $usage, "\n";
    exit 2;
}

my @files;
sub walk {
    my ($dir) = @_;
    opendir my $dh, $dir or die "Cannot open directory\n";
    while (my $name = readdir($dh)) {
        if ($name eq "." || $name eq ".." || $name eq ".git") { next; }
        if (!$hidden && $name =~ /^\./) { next; }
        my $file = $dir eq "." ? $name : $dir . "/" . $name;
        if (-l $file) { next; }
        if (-d _) { walk($file); }
        elsif (-f _) { push @files, $file; }
    }
    closedir $dh;
}

my $git = 0;
my $prefix = $root;
if ($root !~ /\/$/) { $prefix .= "/"; }
if (-f $root) { push @files, $root; }
elsif (!-d $root) { print STDERR "No such path: ", $root, "\n"; exit 2; }
elsif ($all) { walk($root); }
elsif ($root =~ /^(\/|\.\.)/) {
    print STDERR "Use a repository-relative path or --no-ignore\n";
    exit 2;
}
else {
    if ($tracked) { @files = `git -c core.quotepath=false ls-files --cached`; }
    else { @files = `git -c core.quotepath=false ls-files --cached --others --exclude-standard 2>/dev/null`; }
    if ($? == 0) { $git = 1; }
    elsif ($tracked) { exit 2; }
    else { walk($root); }
}

# Each thread owns a chunk of paths. Joining in launch order preserves
# the traversal order without locking stdout for each matching file.
sub count_files {
    my ($pattern, @paths) = @_;
    my @out;
    for my $file (@paths) {
        if (-B $file) { next; }
        open my $fh, "<", $file or die "Cannot open file\n";
        my $hits = 0;
        while (my $text = <$fh>) {
            if ($text =~ /$pattern/) { $hits++; }
        }
        close $fh;
        if ($hits) { push @out, $file, ":", $hits, "\n"; }
    }
    return join("", @out);
}

my $found = 0;
my $simple_count = $count && !$list && !$quiet && !$invert && !$fold && !$fixed;
my @batch;
for my $file (@files) {
    if ($git) {
        chomp($file);
        if ($root ne "." && index($file, $prefix) != 0 && index("./" . $file, $prefix) != 0) { next; }
        if (!$hidden && ($file =~ /^\./ || $file =~ /\/\./)) { next; }
        if (-l $file || !-f _) { next; }
    }
    if (length($filter) && $file !~ /$filter/) { next; }
    if ($files_only) { print $file, "\n"; $found = 1; next; }
    if ($simple_count) { push @batch, $file; next; }

    if (-B $file) { next; }
    open my $fh, "<", $file or die "Cannot open file\n";
    my $hits = 0;
    my $line = 0;
    while (my $text = <$fh>) {
        if ($numbers) { $line++; }
        my $hit = $fixed ? index($text, $pattern) >= 0 : ($fold ? $text =~ /$pattern/i : $text =~ /$pattern/);
        if ($hit == $invert) { next; }
        $found = 1;
        if ($quiet) { exit 0; }
        if ($list) { print $file, "\n"; last; }
        $hits++;
        if (!$count) {
            print $file, ":";
            if ($numbers) { print $line, ":"; }
            chomp($text);
            print $text, "\n";
        }
    }
    close $fh;
    if ($count && $hits) { print $file, ":", $hits, "\n"; }
}

if (scalar @batch) {
    if (!$jobs) { $jobs = 12; }
    my $size = int((scalar @batch + $jobs - 1) / $jobs);
    my @workers;
    my $i = 0;
    while ($i < scalar @batch) {
        my @chunk;
        while ($i < scalar @batch && scalar @chunk < $size) {
            push @chunk, $batch[$i++];
        }
        my $worker = threads->create("count_files", $pattern, @chunk);
        push @workers, $worker;
    }
    for my $worker (@workers) {
        my $output = $worker->join();
        if (length($output)) { print $output; $found = 1; }
    }
}
exit ($found ? 0 : 1);
