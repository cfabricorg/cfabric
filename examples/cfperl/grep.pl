#!/usr/bin/env perl
use threads;
use Thread::Queue;

# Run from the repository root. All command strings are constant.
my $usage = 'usage: grep.pl [-j N] [-n] [-c] [-l] [-q] [-v] [-i | -F] [--hidden] [--tracked | --no-ignore] [--path-regex RE] [--files | PATTERN] [PATH]';
my $jobs = 0;
my $file_jobs = 1;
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
        my $index = 0;
        while ($left > 0) {
            if (read($idx, $buf, 62) != 62) { last; }
            my $len = unpack("x60n", $buf);
            if (!$len || $len >= 4095) { last; }
            my $name;
            if (read($idx, $name, $len) != $len) { last; }
            my $pad = 8 - (62 + $len) % 8;
            if (read($idx, $buf, $pad) != $pad || unpack("C", $buf) != 0) { last; }
            $index++;
            $tracked_path{$name} = $index;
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
# Keep discovery results in index order without a second path hash.
# Slot zero is unused so a missing lookup is always false.
my @present;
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
            else {
                my $index = $tracked_path{$file};
                if ($index) { $present[$index] = $file; }
                elsif (!$tracked) { $checking = 0; last; }
            }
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
        for my $path (@present) {
            if (defined($path)) { push @files, $path; }
        }
    } else {
        if ($tracked) { @files = `git -c core.quotepath=false ls-files --cached`; }
        else { @files = `git -c core.quotepath=false ls-files --cached --others --exclude-standard 2>/dev/null`; }
        if ($? == 0) { $git = 1; }
        elsif ($tracked) { exit 2; }
        else { walk($root); }
    }
}

# Keep the read/test loops simple so CFPerl can scan blocks and copy only
# the selected lines. A single worker can print directly in discovery order.
sub count_files {
    my ($pattern, $fixed, $fold, $invert, @paths) = @_;
    my @out;
    for my $file (@paths) {
        # cfperl: parallel $file_jobs
        open INPUT, "<", $file or die "Cannot open file\n";
        if (-B INPUT) { close INPUT; next; }
        my $hits = 0;
        while (my $text = <INPUT>) {
            if (($fixed ? index($text, $pattern) >= 0 :
                 ($fold ? $text =~ /$pattern/i : $text =~ /$pattern/)) != !!$invert) { $hits++; }
        }
        close INPUT;
        if ($hits) { push @out, $file, ":", $hits, "\n"; }
    }
    return join("", @out);
}

sub matching_lines {
    my ($pattern, $fixed, $fold, $invert, $sink, @paths) = @_;
    for my $file (@paths) {
        my $prefix = $file . ":";
        my $buf = "";
        open INPUT, "<", $file or die "Cannot open file\n";
        if (-B INPUT) { close INPUT; next; }
        while (my $text = <INPUT>) {
            if (($fixed ? index($text, $pattern) >= 0 :
                 ($fold ? $text =~ /$pattern/i : $text =~ /$pattern/)) != !!$invert) {
                chomp($text);
                $buf .= $prefix . $text . "\n";
                if (length($buf) >= 65536) {
                    $sink->enqueue($buf);
                    $buf = "";
                }
            }
        }
        close INPUT;
        if (length($buf)) { $sink->enqueue($buf); }
    }
}

sub numbered_lines {
    my ($pattern, $fixed, $fold, $invert, $sink, @paths) = @_;
    for my $file (@paths) {
        my $prefix = $file . ":";
        my $buf = "";
        open INPUT, "<", $file or die "Cannot open file\n";
        if (-B INPUT) { close INPUT; next; }
        my $line = 0;
        while (my $text = <INPUT>) {
            $line++;
            if (($fixed ? index($text, $pattern) >= 0 :
                 ($fold ? $text =~ /$pattern/i : $text =~ /$pattern/)) != !!$invert) {
                chomp($text);
                $buf .= $prefix . $line . ":" . $text . "\n";
                if (length($buf) >= 65536) {
                    $sink->enqueue($buf);
                    $buf = "";
                }
            }
        }
        close INPUT;
        if (length($buf)) { $sink->enqueue($buf); }
    }
}

sub print_lines {
    my ($pattern, $fixed, $fold, $invert, @paths) = @_;
    my $hits = 0;
    for my $file (@paths) {
        my $prefix = $file . ":";
        # cfperl: parallel $file_jobs
        open INPUT, "<", $file or die "Cannot open file\n";
        if (-B INPUT) { close INPUT; next; }
        while (my $text = <INPUT>) {
            if (($fixed ? index($text, $pattern) >= 0 :
                 ($fold ? $text =~ /$pattern/i : $text =~ /$pattern/)) != !!$invert) {
                chomp($text);
                print $prefix, $text, "\n";
                $hits++;
            }
        }
        close INPUT;
    }
    return $hits;
}

sub print_numbered {
    my ($pattern, $fixed, $fold, $invert, @paths) = @_;
    my $hits = 0;
    for my $file (@paths) {
        my $prefix = $file . ":";
        # cfperl: parallel $file_jobs
        open INPUT, "<", $file or die "Cannot open file\n";
        if (-B INPUT) { close INPUT; next; }
        my $line = 0;
        while (my $text = <INPUT>) {
            $line++;
            if (($fixed ? index($text, $pattern) >= 0 :
                 ($fold ? $text =~ /$pattern/i : $text =~ /$pattern/)) != !!$invert) {
                chomp($text);
                print $prefix, $line, ":", $text, "\n";
                $hits++;
            }
        }
        close INPUT;
    }
    return $hits;
}

# Claim a file and its destination together. Count results are small and
# can share one queue. For text, send an end marker even for skipped files.
sub search_files {
    my ($pattern, $fixed, $fold, $invert, $count, $numbers, $work, $done) = @_;
    while (1) {
        my ($dest, $file) = $work->dequeue(2);
        if (!defined($dest)) { last; }
        if ($count) {
            my $output = count_files($pattern, $fixed, $fold, $invert, $file);
            if (length($output)) { $done->enqueue($dest, $output); }
        } else {
            if ($numbers) { numbered_lines($pattern, $fixed, $fold, $invert, $dest, $file); }
            else { matching_lines($pattern, $fixed, $fold, $invert, $dest, $file); }
            $dest->enqueue(undef);
        }
    }
    return 1;
}

my $found = 0;
my $parallel = !$list && !$quiet;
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
    if ($parallel) { push @batch, $file; next; }

    open INPUT, "<", $file or die "Cannot open file\n";
    if (-B INPUT) { close INPUT; next; }
    my $hits = 0;
    my $line = 0;
    while (my $text = <INPUT>) {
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
            print $text;
            if ($text !~ /\n/) { print "\n"; }
        }
    }
    close INPUT;
    if ($count && $hits) { print $file, ":", $hits, "\n"; }
}

if (scalar @batch) {
    if (scalar @batch == 1) {
        $file_jobs = $jobs ? $jobs : 8;
        if ($count) {
            my $result = count_files($pattern, $fixed, $fold, $invert, $batch[0]);
            if (length($result)) { print $result; exit 0; }
            exit 1;
        }
    }
    # Streaming also keeps the main thread busy draining ordered output.
    if (!$jobs) { $jobs = $count ? 12 : 8; }
    if ($jobs > scalar @batch) { $jobs = scalar @batch; }
    if ($jobs == 1) {
        for my $file (@batch) {
            if ($count) {
                my $result = count_files($pattern, $fixed, $fold, $invert, $file);
                if (length($result)) { print $result; $found = 1; }
            } else {
                my $hits = $numbers ? print_numbered($pattern, $fixed, $fold, $invert, $file)
                                    : print_lines($pattern, $fixed, $fold, $invert, $file);
                if ($hits) { $found = 1; }
            }
        }
        exit ($found ? 0 : 1);
    }
    my $work = Thread::Queue->new();
    my $done = Thread::Queue->new();
    # Reuse a small window of reply queues. Only recycle a slot after
    # consuming its end marker, so a slow first file bounds later output.
    my @streams;
    my $window = 32 * $jobs;
    if ($window > 512) { $window = 512; }
    if ($window > scalar @batch) { $window = scalar @batch; }
    # Share a 64 MiB target across active files. Let a few large files
    # scan further ahead without multiplying that allowance on wide trees.
    my $depth = int(1024 / $window);
    if ($depth > 256) { $depth = 256; }
    my $i = 0;
    while ($i < scalar @batch && ($count || $i < $window)) {
        if ($count) { $work->enqueue($i, $batch[$i]); }
        else {
            my $stream = Thread::Queue->new();
            $stream->limit() = $depth;
            push @streams, $stream;
            $work->enqueue($stream, $batch[$i]);
        }
        $i++;
    }
    # Let idle workers exit while the reader drains the final results.
    if ($i == scalar @batch) { $work->end(); }
    my @workers;
    # Counts have no live output consumer. Use the calling thread for
    # one share of the work instead of parking it in join().
    my $children = $count ? $jobs - 1 : $jobs;
    while (scalar @workers < $children) {
        my $worker = threads->create("run_worker", $pattern, $fixed, $fold, $invert, $count, $numbers, $work, $done);
        push @workers, $worker;
    }
    if ($count) {
        search_files($pattern, $fixed, $fold, $invert, $count, $numbers, $work, $done);
    } else {
        my $slot = 0;
        for my $file (@batch) {
            my $stream = $streams[$slot];
            while (my $chunk = $stream->dequeue()) {
                print $chunk;
                $found = 1;
            }
            if ($i < scalar @batch) {
                $work->enqueue($stream, $batch[$i]);
                $i++;
                if ($i == scalar @batch) { $work->end(); }
            }
            $slot++;
            if ($slot == $window) { $slot = 0; }
        }
    }
    for my $worker (@workers) {
        if (!$worker->join()) { die "Search worker failed\n"; }
    }
    if ($count) {
        my @results;
        while (1) {
            my ($index, $value) = $done->dequeue_nb(2);
            if (!defined($index)) { last; }
            $results[$index] = $value;
            $found = 1;
        }
        print @results;
    }
}
exit ($found ? 0 : 1);

# CFPerl fatal errors exit the process. Stock Perl unwinds just the
# worker, which would leave the reader waiting for its end marker.
=begin cfabric

sub run_worker {
    my ($pattern, $fixed, $fold, $invert, $count, $numbers, $work, $done) = @_;
    return search_files($pattern, $fixed, $fold, $invert, $count, $numbers, $work, $done);
}
__END__

=end cfabric

=cut

sub run_worker {
    my $ok = eval { search_files(@_) };
    if (!$ok) { warn $@; exit 255; }
    return $ok;
}

=head1 NAME

grep.pl - search a source tree using Perl regular expressions and Git ignore rules

=head1 SYNOPSIS

  perl examples/cfperl/grep.pl [OPTIONS] [--] PATTERN [PATH]
  perl examples/cfperl/grep.pl [OPTIONS] --files [PATH]

  ./cfabric --exe -o /tmp/cfgrep examples/cfperl/grep.pl
  /tmp/cfgrep -n -i '^(error|warn)' src
  /tmp/cfgrep --tracked -c -j 4 'return' src
  /tmp/cfgrep --files --path-regex '\.pl$' examples

=head1 DESCRIPTION

Run from the repository root with a thread-enabled Perl or compile the
same script with CFPerl. PATH defaults to the current directory. Supply
one file or a repository-relative directory. Each selected line prints
as C<path:text>, even for a single file.

Pass each option separately before PATTERN. Use C<--> to end option
processing when the pattern starts with a dash.

=head1 OPTIONS

=over 4

=item B<-n>

Include the one-based line number in C<path:line:text>.

=item B<-c>

Print C<path:count> for files with selected lines. Each line counts once,
even if the pattern matches several times.

=item B<-j> I<N>

Use up to I<N> workers for plain matches, B<-n> or B<-c>. Set I<N> to 1
through 32, or use 0 (the default) for up to 8 workers printing matches
and 12 workers counting matches across files. For one regular file of
at least 2 MiB, the native program uses up to 8 workers by default on
64-bit Linux and macOS. They read separate ranges and print complete lines
in file order. B<-j 1> disables splitting. For multiple files workers take
the next file from a shared queue as they finish. Plain and numbered searches
print directly with one worker. With multiple workers the main thread drains
chunks in file discovery order while the workers search. The window holds
up to 32 files per worker and at most 512 files overall. They share a
budget of 1024 queued chunks with at most 256 per file.
A chunk ends at the first complete line reaching 64 KiB or at end of file.
Counts are printed after all workers finish.
B<-F>, B<-i> and B<-v> use the same parallel paths. B<-l> and B<-q>
use the serial search loop to stop at the first qualifying line.

=item B<-l>

Print each matching path once and skip the rest of that file.

=item B<-q>

Stop at the first selected line without printing anything.

=item B<-v>

Select lines that do not match.

=item B<-i>

Ignore case. CFPerl folds ASCII letters only.

=item B<-F>

Match a literal string. This option cannot be combined with B<-i>.

=item B<--files>

List candidate paths without inspecting their contents. Omit PATTERN.
This listing includes binary files.

=item B<--path-regex> I<RE>

Keep only paths matching the case-sensitive regular expression I<RE>.
This filter also applies to an explicitly named file and to B<--files>.

=item B<--hidden>

Include dotfiles and hidden directories during directory searches.

=item B<--tracked>

Restrict directory searches to files tracked by Git.

=item B<--no-ignore>

Walk the directory directly, including ignored files. This accepts
absolute directory paths and cannot be combined with B<--tracked>.

=item B<--help>

Print the command syntax and exit.

=back

=head1 FILE SELECTION

By default, directory searches include tracked files and untracked
files allowed by Git's ignore rules. The script can read a regular
version 2 Git index directly. It runs C<git ls-files> when it needs
Git to resolve ignore rules or cannot use the index. If that command
fails, the script walks the directory unless B<--tracked> was requested.

Directory searches skip symlinks and the F<.git> directory. Naming a
file explicitly bypasses directory discovery. Content searches skip
files classified as binary by Perl's C<-B> test.

=head1 EXAMPLES

Find files containing a literal command-line option, then check whether
any tracked C file still contains a TODO.

  /tmp/cfgrep -l -F -- '--help' src
  /tmp/cfgrep --tracked --path-regex '\.c$' -q 'TODO' src

=head1 EXIT STATUS

Exit 0 indicates a selected line, a listed path in B<--files> mode or
a request for help. Exit 1 indicates an empty result. Invalid arguments,
a missing path or failed Git enumeration with B<--tracked> give exit 2.
File access errors can also terminate the script with a diagnostic.

=head1 LIMITATIONS

CFPerl matches bytes and supports groups, alternatives, character classes,
outer anchors and the quantifiers C<*>, C<+> and C<?>. Use stock Perl
for patterns requiring backreferences or counted repetition. The Git
fallback reads one path per line and cannot decode Git-quoted filenames.
The script does not read F<.rgignore> files.

=cut
