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

# A regular v2 index can prove every candidate is tracked. Only Git can
# decide which untracked paths survive all local and global ignore rules.
my %tracked_path;
my @ordered;
my $checking = 0;
sub load_index {
    if (!-d ".git" || !-f ".git/index" || !-f ".git/HEAD") { return 0; }
    if (defined($ENV{GIT_DIR}) || defined($ENV{GIT_WORK_TREE}) ||
        defined($ENV{GIT_INDEX_FILE})) { return 0; }
    open my $idx, "<", ".git/index" or die "Cannot open Git index\n";
    my $buf;
    my $ok = 0;
    if (read($idx, $buf, 12) == 12 && unpack("N", $buf) == 0x44495243 &&
        unpack("x4N", $buf) == 2) {
        my $left = unpack("x8N", $buf);
        while ($left > 0) {
            if (read($idx, $buf, 62) != 62) { last; }
            my $len = unpack("x60n", $buf);
            if (!$len || $len >= 4095) { last; }
            my $name;
            if (read($idx, $name, $len) != $len) { last; }
            my $pad = 8 - (62 + $len) % 8;
            if (read($idx, $buf, $pad) != $pad || unpack("C", $buf) != 0) { last; }
            push @ordered, $name;
            $tracked_path{$name} = scalar @ordered;
            $left--;
        }
        # A split index may omit entries stored in a separate shared index.
        # Only skip optional extensions (uppercase signature), then require
        # the ordinary 20-byte trailer.
        while (!$left) {
            my $got = read($idx, $buf, 20);
            if ($got != 20) { last; }
            my $extra;
            if (read($idx, $extra, 1) == 0) { $ok = 1; last; }
            my $tag = unpack("C", $buf);
            my $size = unpack("x4N", $buf);
            if ($tag < 65 || $tag > 90 || $size < 13 || $size > 1048576) { last; }
            if (read($idx, $buf, $size - 13) != $size - 13) { last; }
        }
    }
    close $idx;
    return $ok;
}

my @files;
my %present;
sub walk {
    my ($dir) = @_;
    opendir my $dh, $dir or die "Cannot open directory\n";
    while (my $name = readdir($dh)) {
        if ($name eq "." || $name eq ".." || $name eq ".git") { next; }
        if (!$hidden && $name =~ /^\./) { next; }
        my $file = $dir eq "." ? $name : $dir . "/" . $name;
        if (-l $file) { next; }
        if (-d _) {
            my $verify = $checking;
            walk($file);
            if ($verify && !$checking) { last; }
        }
        elsif (-f _) {
            if (!$checking) { push @files, $file; }
            elsif ($tracked_path{$file}) { $present{$file} = 1; }
            elsif (!$tracked) { $checking = 0; last; }
        }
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
    if ($root !~ /^\.\// && $root !~ /\/$/ && load_index()) {
        $checking = 1;
        walk($root);
    }
    if ($checking) {
        for my $path (@ordered) {
            if ($present{$path}) { push @files, $path; }
        }
    } else {
        if ($tracked) { @files = `git -c core.quotepath=false ls-files --cached`; }
        else { @files = `git -c core.quotepath=false ls-files --cached --others --exclude-standard 2>/dev/null`; }
        if ($? == 0) { $git = 1; }
        elsif ($tracked) { exit 2; }
        else { walk($root); }
    }
}

# Each thread owns a chunk of paths. Joining in launch order preserves
# the traversal order without locking stdout for each matching file.
sub count_files {
    my ($pattern, @paths) = @_;
    my @out;
    for my $file (@paths) {
        open INPUT, "<", $file or die "Cannot open file\n";
        if (-B INPUT) { close INPUT; next; }
        my $hits = 0;
        while (my $text = <INPUT>) {
            if ($text =~ /$pattern/) { $hits++; }
        }
        close INPUT;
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
