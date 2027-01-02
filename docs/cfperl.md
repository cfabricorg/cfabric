# CFPerl

CFabric compiles a subset of Perl 5 to native code. Run a script directly
with the JIT or build a standalone program. Neither mode needs a Perl
installation. The frontend recognizes `.pl`, `.pm`, and the language names
`cfperl`, `perl`, `perl5` and `miniperl`. Use `cfperl` as the frontend name in
`FRONTENDS` and as the feature name in `cfpkg` builds.

```sh
make
./cfabric examples/cfperl/hello.pl
./cfabric --lang=cfperl -e 'my $x = 6 * 7; print $x; print "\n";'
./cfabric --exe -o /tmp/cfgrep examples/cfperl/grep.pl
/tmp/cfgrep --tracked -n 'use threads' examples/cfperl
```

## Examples

Start with [hello.pl](../examples/cfperl/hello.pl) or try
[grep.pl](../examples/cfperl/grep.pl) on a real source tree. Run
`perldoc -F examples/cfperl/grep.pl` for the search manual.

| Example | What it demonstrates |
|---|---|
| [math.pl](../examples/cfperl/math.pl) | Recursive factorials, Euclid's algorithm and a stack for binary conversion on small targets |
| [primes.pl](../examples/cfperl/primes.pl) | Count primes and sum the first million squares with 64-bit arithmetic |
| [art.pl](../examples/cfperl/art.pl) | Draw a checkerboard diamond and a Sierpinski triangle using loops and string concatenation |
| [counts.pl](../examples/cfperl/counts.pl) | Count repeated input lines with a hash and print the keys in sorted order |
| [files.pl](../examples/cfperl/files.pl) | Filter directory entries by regex and count lines and bytes per script |
| [objects.pl](../examples/cfperl/objects.pl) | Inherit a constructor, override a method and chain calls |
| [shell.pl](../examples/cfperl/shell.pl) | Run a command, capture output and check the exit status |
| [extern.pl](../examples/cfperl/extern.pl) | Pass C strings and directory handles and read fields of a borrowed C structure |
| [spacer.pl](../examples/cfperl/spacer.pl) | [Load an installed CPAN module](#reusing-cpan-source) |
| [client.pl](../examples/cfperl/client.pl) | [Exchange a line over TCP](#loopback-socket-example) using a native adapter |
| [pipe.pl](../examples/cfperl/pipe.pl) | Read a subprocess byte by byte through libc |

## What the subset covers

| Feature | Examples |
|---|---|
| Scalars | Strings, integers, decimal literals, `undef`, `defined`, `length`, `int` |
| Operators | Arithmetic, comparisons, `eq`, `ne`, `.`, `.=`, `++`, `--`, short-circuit logic, ternary |
| Control flow | `if`, `elsif`, `else`, `unless`, `while`, `until`, `for`, `foreach`, `next`, `last` |
| Arrays | `my @a = (1, "two")`, `qw(one two)`, `$a[-1]`, `push`, `pop`, `shift`, `unshift`, `join`, lexical `sort` |
| Hashes | `my %h = (name => "Ada")`, `$h{name}`, `keys`, `values`, `exists`, `delete` |
| Subroutines | `sub f { my ($x, $y) = @_; ... }`, `sub f($x, $y) { ... }`, recursion |
| Output | `print`, `say`, `print STDERR`, `print {$fh}`, `exit`, `die` |

### Streams, directories and commands

Run these examples from the repository root on a POSIX host.

```sh
printf 'pear\napple\npear\n' | ./cfabric examples/cfperl/counts.pl
./cfabric examples/cfperl/files.pl examples/cfperl
./cfabric examples/cfperl/shell.pl
```

Use `open my $fh, "<", $path or die "open failed\n";` to read a file.
Modes `>` and `>>` write and append. Use `close $fh;` when done.
A scalar read returns one line including its newline. A bare read in
`while (<STDIN>)` assigns to `$_`. In an array initializer, `<STDIN>` reads
the remaining lines. This loop prints the first occurrence of each line.

```perl
my %seen;
while (<STDIN>) {
    chomp;
    print $_, "\n" unless $seen{$_}++;
}
```

Directory reads support scalar iteration and collecting the remaining names.
The array retains the names after the directory closes.

```perl
opendir my $dir, "." or die "opendir failed\n";
my @names = readdir($dir);
closedir $dir;
print join("\n", sort @names), "\n";
```

`system("echo direct")` inherits stdout. Backticks capture stdout in a
scalar and preserve trailing newlines. In an array initializer, backticks
return a list of lines. Hosted programs can also use `index($text, $needle)`,
`-d`, `-f`, `-l` and `-B` (a NUL in the first 8192 bytes).
On a seekable input handle, `-B INPUT` probes without disturbing the file
position or reopening the path. Use
`-d _` or `-f _` to reuse the result of the previous `-l`, `-d` or `-f` test. `$?` holds the raw wait status.
Use trusted command strings. [shell.pl](../examples/cfperl/shell.pl)
works under stock Perl too. [pipe.pl](../examples/cfperl/pipe.pl)
uses native `popen`, `fgetc` and `pclose` to process one byte at a time.

For binary input, `read($fh, $buf, $n)` stores up to `$n` bytes. The supported
`unpack` templates are `C`, `n` and `N` for one byte or big-endian 16/32-bit values,
optionally preceded by a byte skip such as `x4N`. Read environment variables
with `$ENV{NAME}`.

The hosted dynamic runtime represents strings as a pointer and a byte
length. Embedded NULs survive comparisons, hash lookups, `index`, regex
matches, concatenation, `join` and output. `chomp` can shorten a view while
other variables still refer to the full string. Calls to C APIs such as
`fopen` and `getenv` use a reusable per-thread buffer to supply a trailing
NUL. File names and environment variable names must be valid C strings.

For numeric comparisons, CFPerl infers integer results from expressions
such as `index($text, $pattern) >= 0` and `length($text) == 3`. It uses
signed machine integers when both operands are known to be integral in
numeric context and at least one has a small enough range to preserve
the result of a double comparison. Other numeric comparisons still use
`double`. Increment and decrement check the scalar at runtime and use
integer arithmetic when the input is a tagged integer and the result
fits in 31 signed bits.

Consecutive `$s .= $part` operations in the dynamic runtime can reuse
spare capacity in the latest append result on each thread. Earlier values
keep their own byte lengths, so saving a prefix or passing it to a worker
does not require copying the growing string. Appending to a saved prefix
starts a separate buffer once the original has grown past it.

In a loop such as `while (my $line = <STDIN>) { print $line; }`, CFPerl
can borrow the input buffer for one iteration. If the body saves the line,
calls a user subroutine or reads again, CFPerl keeps an independent copy.

### Regular expressions

A bare pattern searches `$_`. Use `=~` or `!~` to test another scalar.

```perl
while (<STDIN>) {
    print $_ if /^(error|warn):\s+\w+/i && $_ !~ /ignored/;
}
```

Use `substr($text, $offset[, $length])` for byte slices, including
negative offsets and lengths. The file test `-s $path` returns the size
in bytes or undef when stat fails.

The native extension `cf_match_span($text, $pattern, $from, $flags, $end)`
returns the zero-based start of the leftmost nonempty match at
or after byte offset `$from`. Plain literal alternatives use branch order
to resolve ties. Other regexes choose the longest match. It sets the scalar `$end` to the exclusive
end offset on success and returns -1 on failure. Flags are 0 for regex,
1 for ASCII case folding or 2 for fixed strings. Add 4 to require ASCII
word boundaries on both sides. Anchors refer to the full input string.
The scanner caches the pattern per call site and tracks at most one start
per live DFA state. Use an ordinary regex test for boolean searches.

The dynamic runtime uses `memmem` for literal searches. Anchored literals such as `/^warn:/`,
`/\.c$/` and `/^OK$/` use direct comparisons. On hosted builds with the C
frontend, CFPerl compiles more complex patterns to byte-based deterministic
automata. The compiler computes minimum match lengths and checks for a
required first byte before scanning. For unanchored constant searches it
can emit precomputed transition offsets or pack short fixed alternatives
such as `/(return|break|continue)[ ;]/` into one Shift-And word. Use
`--density` to retain compact byte tables.

Identical patterns share a matcher for each subject representation. No
pattern parsing, backtracking or allocation is needed in the matching
loop. The shared compiler in `src/frontend/re_dfa.h`
supports groups, alternatives, `.` (except newline), ranges, negated classes,
`\d`, `\w`, `\s` and their inverses, and `*`, `+`, `?`. Use outer `^` and `$`
anchors around grouped alternatives. CFPerl accepts a final newline before
the end of input for `$`. Case folding with `/i` is ASCII only.

A scalar pattern such as `$line =~ /$pattern/i` includes the shared DFA
compiler in the executable and caches the last pattern per match site.
Literal-only programs omit this compiler. Matches are boolean. Captures,
substitutions, backreferences and counted repetition are unsupported.
The compiler limits automata to 63 consuming atoms, 32 nested groups and
127 live states. See `bench/benchmark_regex.c` for a matching-only comparison.

### Search a source tree

[grep.pl](../examples/cfperl/grep.pl) runs under Perl and as a native executable.
From the repository root, try the following commands.

```sh
./cfabric --exe -o /tmp/cfgrep examples/cfperl/grep.pl
/tmp/cfgrep -n -i '^(error|warn)' src
/tmp/cfgrep --tracked -c 'return' src
/tmp/cfgrep --files --path-regex '\.pl$' examples
perl examples/cfperl/grep.pl -l -F 'cf_re_compile' src
```

The script uses the standard Perl modules `threads` and `Thread::Queue`
for counts and plain matches. Both runtimes run the same code.
See [How we made a Perl grep fast](../doc/grep-perl.md) for a walkthrough
of the generated scanner, ordered parallel output and benchmark results.

On Linux and macOS, a `readdir` loop can use the directory entry's file
type for an immediate `-l $path` test and the following `-d _` or `-f _`
tests. CFPerl checks that the parent and filename match the current
entry. It falls back to `lstat` for unknown types, other paths or
intervening operations that could change the directory.

### Threads

```perl
use threads;
sub square { my ($n) = @_; return $n * $n; }
my $t = threads->create("square", 9);
print $t->join(), "\n";
```

On hosted pthread targets CFPerl supports named subs in the current package,
scalar arguments with an optional trailing array, and one scalar result.
Pass worker inputs explicitly. Workers start with their own empty globals,
value arena, regex caches and reusable line buffer. CFPerl does not clone
the entire Perl interpreter, share mutable objects, or propagate thread
exceptions. A fatal error exits the process. Join each handle in its creating
thread. CFPerl waits for remaining workers on normal exit.
When a worker returns a large string on its own arena page, the parent
can take ownership of that page at join time. By default, joining frees
the remaining worker pages.

With `use Thread::Queue;`, a queue created by `Thread::Queue->new(...)`
can be passed to workers. The supported subset takes scalar values in
the constructor and `enqueue(...)`. Use `$q->dequeue_nb()` to retrieve
one item or `my ($i, $value) = $q->dequeue_nb(2);` for a batch. The
literal count must match the number of scalar destinations. Each batch
is atomic. Missing items are `undef`. The creating thread owns the queue
until its children finish. Queue entries retain the bytes they carry
after the producer exits.

Use `$q->dequeue()` to wait for one item or `my ($i, $value) = $q->dequeue(2);`
to wait for a complete batch. The requested batch size must fit the
queue limit when one is set. Set `$q->limit() = 2;` to make
producers wait when two or more items are pending. A batch that starts
below the limit enters together. A zero limit removes the bound.
`$q->end()` wakes waiting consumers. They can drain any remaining items,
including a final partial batch, then receive `undef` without waiting.
Enqueuing after `end()` is an error.
A queue can carry another queue created by the same thread, so a worker
can receive a job and its reply queue in one operation. Drain bounded
queues before joining their producers. For example, a producer can send
nonempty text chunks followed by `undef`. The consumer can print and
release each chunk in `while (my $part = $q->dequeue()) { print $part; }`.
Like any Perl truth test this also stops at the string `"0"` or a numeric zero.

When a worker scans blocks using a scalar pattern argument, the parent
can compile that argument before launching the first worker. Workers
with the same pattern bytes and case-folding flag share its immutable
matcher and search plan. The parent keeps the plan alive until all jobs
have joined. Different patterns and reassigned arguments fall back to
the worker's local cache. No lock is needed in the matching loop.

### Counting and collecting matching lines

With the dynamic value runtime, CFPerl can scan records in blocks and
copy only the lines selected by a regex. These loops reuse the input buffer.

```perl
while (my $s = <$fh>) { if ($s =~ /$pattern/) { $n++; } }
while (my $s = <$fh>) { if ($s =~ /needle/) { $n++; } }
while (<STDIN>) { if (/^(error|warn):/i) { $n++; } }
while (my $s = <$fh>) { if ($s =~ /$pattern/) { push @matches, $s; } }
```

Constant patterns generate a bounded matcher at compile time. Scalar
patterns use the shared matcher when available. Otherwise the scanner
prepares them on the first input record. Invalid patterns only report
an error if a record reaches the match. A single push of the
unmodified input line preserves its original line ending. When a subroutine
only uses a private array for `chomp($s); push @out, $prefix, $s, "\n";`
and ends in `return join("", @out);`, the scanner can append directly to
one growing result buffer. Reading an array element or using the array
elsewhere keeps ordinary array semantics.

When a read-only `open`, the search loop and `close` form one sequence,
CFPerl can read blocks directly from the file descriptor. It also recognizes
the binary-file guard in `grep.pl` and checks the first 8192 bytes of the
same input buffer. A NUL after that probe is ordinary data and does not
truncate a line. A handle already used for other reads keeps its stdio
buffer and position.

For unanchored literal searches, CFPerl uses estimated byte frequencies
to choose two probe positions. ARM64 NEON and x86-64 SSE2 check 64
positions per iteration. ARM64 packs the comparison results into a
64-bit mask and counts trailing zeros to find the first candidate.
An empty mask yields 64. SSE2 selects a lane only on a hit.
Shorter spans use 16 positions or a scalar tail. The portable
little-endian path checks eight positions. Both loads stay inside the
input span. Each candidate gets a full comparison. Anchored literals
probe a newline next to the first or last byte and handle the first and
last records separately. `index` uses the same bounded search with the
first and last bytes.

For scalar regexes with a required literal, the scanner searches entire
blocks for that literal. For patterns like `[a-z]+->[a-z]+`, the compiler
precomputes which bytes can appear immediately before and after the
literal. For `return[ ;]` only the following byte matters, and for
`[a-z]+->` only the preceding byte matters. When a single byte has an
ASCII range on one side or the same range on both, ARM64 NEON tests
63 or 62 positions per 64-byte window. It builds masks for the range and
the separator from the same loads. Windows overlap by one byte per
required neighbor. The portable little-endian path tests seven or six
positions per eight-byte load for frequent separators and uses `memchr`
for sparse ones. Other patterns can require a full record
match.

For dense matches, ARM64 builds a newline mask from the same loads as
the match mask. Adding the matches to a mask of non-newline bytes carries
the first hit to the next newline. Further hits on the same line leave
the carry set. A population count then gives the number of matching
lines, with one carry bit saved for the next window. Numbered output
uses the selected newline positions to locate each matching record.
This also works for single ranges such as `[0-9]+`, dot and frequent
one-byte literals. Sparse literal searches keep using `memchr`.

For adjacent classes such as `[A-Z][a-z]+` and `[0-9][0-9][0-9][0-9]`,
ARM64 can build two membership masks and a newline mask from the same
loads. For four digits it intersects the digit mask with a copy shifted by
one position, then intersects that result with a copy shifted by two.
This handles one or two consecutive runs spanning up to 16 required bytes.
An unanchored outer repetition can be reduced to one occurrence. The
scanner keeps the full match width as lookahead for a trailing `$`.

For a single anchored byte or class, shifting the newline mask selects
line starts or ends. Each window consumes 63 bytes, keeping the last
byte as lookahead for `$` and passing the preceding newline bit to the
next window for `^`. For whole-line repetitions such as `^[a-z]+$`, the
scanner looks for bytes outside the class and inverts the selection.
Adjacent newline bits distinguish empty lines for `+`, `*` and `?`.

In count mode, an anchored literal of two to eight bytes can match at
most once per line. ARM64 filters candidate starts by the first byte,
last byte and newline positions, then counts verified starts directly.
Windows overlap by the literal length to include the following newline.
Sparse prefixes keep the existing search for newline plus first byte.

ARM64 also handles noncontiguous byte classes such as `[0-9a-fA-F]+`
and `\w+` with two 16-byte tables. Each high nibble selects a row of
accepted low nibbles. Identical rows share a bit. Two NEON table lookups
and a bit test classify each byte while the same loads supply newline
positions. Classes with more than eight distinct nonempty rows keep
the DFA path.

For complex patterns, a common field name can make a poor filter.
The compiler follows transitions across each boundary before the first
possible accepting position, including paths around optional groups.
When every path requires one of up to four pairs of bytes at the same
spacing, the scanner can test those pairs together. For example, in
`"level":"(WARN|ERROR)"` every match contains `WA` or `ER`.
For a block of at least 8 KiB, the vector scanner samples the first
4 KiB to choose a sparse filter. Workers share the compiled options
and make this choice locally. The full matcher verifies each candidate
record, so a change in the data distribution only affects speed.

When a required literal begins every match, the scanner starts verification
at the first candidate and finds the beginning of the line only for output.
For a two-member class after a required literal, the scanner can check
the first literal byte and the choice together. Two more mandatory bytes
can reject short fields before record verification. If the class is
common, a full literal check can resume at a precomputed DFA state.
A leading class such as `[A-Z]+` in an unanchored search needs only
the last byte before the literal. Other interior probes still require
checking the whole record.

For anchored expressions such as `^prefix.*(ERROR|FATAL)$`, the DFA
can jump near the end once the wildcard is active and no earlier
branch remains live. The compiler checks that the suffix has no loops,
then keeps enough input for every suffix position and one byte to
take the wildcard exit. A loop or an unresolved branch that could
still affect the result prevents the jump.

Dense keys can trigger record-by-record matching. Alternatives
such as `(if|while)` can use two pairs when every branch requires one of
them. The SIMD path can check up to four mandatory prefixes such as
`(TODO|FIXME|HACK|XXX)`. It resumes vector scanning when the DFA returns
to its initial state.
When every alternative is exactly two literal bytes, ARM64 count mode
combines up to four pairs into a single match mask. For example, the
two occurrences in `aba` for `(ab|ba)` select the same newline. No
candidate verification or distinguishing byte is needed.

For two to four short alternatives such as `(if|while|for)`, a byte
position that distinguishes all branches can index a precomputed table.
A masked word comparison verifies the entire candidate and a second
table checks any required trailing character class. The DFA handles
the short tail and branches that cannot be distinguished safely.
Short fixed alternatives such as `(return|break|continue)[ ;]`
can use one 32-bit Shift-And mask per byte value. Each worker caches the
masks for its current scalar pattern. A worker allocates a transition
table only when it needs to compile a regex or decode an escaped
literal at that site. Plain literals use the original pattern bytes.
A newline resets matching. The scanner can choose between a fixed
`index` test, a folded regex and a plain regex once per scan when the
subject, pattern and mode flags stay invariant within the test. Fixed
strings containing LF still need record boundaries. ARM64 can invert a
range test directly in its newline mask.

For positive counts of unanchored three- to eight-byte literals, ARM64
tests up to 128 blocks of 64 possible starts at a time. It keeps only
nonempty candidate masks, verifies each word and skips through the next
newline. A hit can suppress candidates across several blocks or beyond
the batch. Frequent hits on short lines switch to scanning newline and
candidate masks together. Long matching lines with many candidates
shrink the next batch to one block so the scanner can skip ahead sooner.
Two-byte probes are exact. They and inverted counts of up to eight-byte
literals use the combined masks from the start. Other inverted counts subtract
positive hits from the record count. For inverted literal output, the
scanner forwards the records between positive matches in order.

For an unanchored ASCII case-insensitive literal, two precomputed byte
masks clear the case bit only at letter positions. NEON or SSE compares
64 candidate starts per window. On little-endian targets, literals up
to eight bytes can then be checked with one masked word load. Neither
step needs a lowercased copy of the input. ARM64 count mode builds a
newline mask from the original bytes before folding for two-byte literals
and inverted searches of up to eight bytes. This counts multiple hits on
one line once and avoids a second pass for inverted counts.

For plain searches and `-n`, a single worker can print directly. The
scanner recognizes `chomp($s); print $prefix, $s, "\n";` with an optional
hit increment. It reuses a 64 KiB output block across files and writes
oversized records from the input buffer. It flushes a partial block at
the end of each file. Interactive input keeps its ordinary line reads.

With `use threads`, place `# cfperl: parallel $workers` before a private
read-only `open` to split a regular file on 64-bit Linux and macOS.
The hint applies to recognized counting and direct printing loops.
Stock Perl ignores this comment. The limit includes the calling thread.
Limits below two, files smaller than 2 MiB and nonregular inputs keep
the serial reader. The binary probe runs once before workers share a
compiled pattern. Use this on files that remain stable during the scan.

Linux workers share a read-only mapping by default. On macOS, each worker
normally uses `pread` with its own buffer. Set `CFPERL_MMAP=1` to request
mapping or `CFPERL_MMAP=0` to force buffered reads. Failed mappings
fall back to buffered reads. Truncating a mapped file can cause SIGBUS.
For ordinary counts each worker claims another range as soon as it
finishes. Ranges are 512 KiB by default. Buffered macOS counts use 1 MiB
when there are at least 4 MiB per worker.

For bounded regexes without a start anchor, the compiler can split a
single record across count workers. Each worker reads every Nth range
with a short overlap. If the first line has at least 512 bytes before
LF, end-anchored searches check only the suffix in the range containing
the LF or final byte. Other eligible counts use this split when the
8 KiB binary probe contains no LF. Workers record one byte per range
and combine partial matches after joining, counting each matching
record once. Other long-line scans try mapping to avoid growing buffers
across record boundaries.

For ordered printing, each of N workers reads every Nth range. Ranges
start at 1 MiB. For short records, the scanner uses the existing 8 KiB
binary probe to estimate how much space filenames and line numbers add.
It can shrink ranges to 64 KiB to keep formatting parallel when a full
output buffer would otherwise force a worker to write mid-range.
Boundaries advance through the next newline, so even a record spanning
several ranges belongs to one worker. For numbered matches, each worker
counts its line breaks and passes the next starting number to its
successor before formatting. Each worker reuses a 2 MiB output buffer
and waits for the previous range to finish printing before its first
write. A worker with no output posts a skip without waiting for its
print turn. The preceding writer consumes these skips in file order.
A worker with buffered output can read the next range and count its
newlines before waiting. Short waits use atomic polling before falling
back to the mutex and condition variable. Larger
records stream directly from the input buffer.

For one file, `grep.pl` uses up to eight workers, with at most one
worker per MiB. For multiple files the default is up to eight workers
when printing and twelve when counting. Fixed strings (`-F`), case
folding (`-i`) and inverted matches (`-v`) use these workers too.
For counts the caller takes jobs from the same queue as its children.
A single worker bypasses both queues.
Use `-j N` to choose a different limit from 1 through 32. The main thread
consumes chunks in file discovery order while the workers scan. A window
of 32 files per worker, capped at 512, limits how far producers can run ahead.
The window divides 1024 queue slots among active files with a maximum
of 256 per file. The scanner can fuse a private
scalar append with a length check, enqueue and reset, as in
`matching_lines` in [grep.pl](../examples/cfperl/grep.pl). A chunk ends
with the record that reaches 64 KiB, so very long records can exceed
that size. This targets 64 MiB of queued output plus crossing records,
in-flight chunks and worker scratch space. With `--no-free`, consumed
messages remain allocated until exit.
Waiting for earlier files can reduce parallelism on dense searches.
Count mode (`-c`) stores only per-file results and prints them after joining.
For numbered lines the scanner counts line breaks in skipped ranges
64 bytes at a time on SIMD targets and formats the line number only on a hit.

See the [cfgrep benchmarks](https://github.com/cfabricorg/cfgrep/blob/main/bench/README.md)
for large-file, ordered output, memory and SIMD comparisons.
For separate DFA construction and scan timings, build and run `bench/benchmark_regex.c`.

### Packages and objects

```perl
package Counter;
sub new {
    my ($class, $start) = @_;
    return bless { value => $start }, $class;
}
sub bump {
    my $self = shift;
    return ++$self->{value};
}

package main;
my $c = Counter->new(41);
print $c->bump(), "\n";
```

Methods receive the class name or object as their first argument. Assigning
an object to another scalar shares the same hash. `ref($c)` gives the
blessed class name. A subclass can declare a single parent with
`our @ISA = ("Counter");`. Method lookup checks the receiver's package
before its parent. [objects.pl](../examples/cfperl/objects.pl) demonstrates
overrides, an inherited constructor and chaining. The example runs under
both CFabric and stock Perl.

### Local modules

A top-level `use Local::Log;` or `require Local::Log;` looks for `Local/Log.pm` in the directories
added by `use lib`, then `-I` directories in command-line order, then beside the entry script. For example,
`use lib qw(lib vendor);` searches `lib` before `vendor`. Later directives
prepend their directories. Paths must be literal and relative paths start
at the compiler's working directory. A quoted `require "./Value.pm";` still
resolves relative to the file containing the directive.
For a path relative to the entry script, write
`use FindBin; use lib "$FindBin::Bin/lib";`. CFPerl resolves this prefix at
compile time in a single double-quoted library path with a literal suffix.
Other FindBin variables and runtime interpolation are unsupported.

For example, put this in `lib/Local/Log.pm`.

```perl
package Local::Log;
use Exporter 'import';
our @EXPORT_OK = qw(important);

sub important {
    my ($line) = @_;
    return $line =~ /^(error|warn):/i;
}
1;
```

The entry script can import `important` into its own package.

```perl
use lib 'lib';
use Local::Log qw(important);
while (<STDIN>) {
    print $_ if important($_);
}
```

| Directive | Initialization | Names available in the caller |
|---|---|---|
| `use Local::Log;` | Before the caller's ordinary statements | Default functions in `@EXPORT` |
| `use Local::Log qw(important);` | Before the caller's ordinary statements | Only the requested functions from `@EXPORT` or `@EXPORT_OK` |
| `use Local::Log ();` | Before the caller's ordinary statements | Qualified calls such as `Local::Log::important($_)` |
| `require Local::Log;` | At this statement | Qualified calls |

End each module with `1;`. CFPerl loads the source at compile time and
emits the initializer once. The executable needs no module files at
runtime. Imported calls use the same compiled functions as qualified
calls. Missing exports and conflicting imports are compile-time errors.

The static `Exporter` subset accepts literal function lists and the older
`our @ISA = qw(Exporter);` form. Export tags, variable exports, custom
import methods, circular dependencies, dynamic require, runtime `@INC`
changes and XS are unsupported.

### Reusing CPAN source

Point `-I` at a distribution's unpacked `lib` directory or an installed
Perl library directory. CFPerl parses the module and its dependencies as
source. Bare `use strict;` and `use warnings;` are accepted without
enabling Perl's checks. CFPerl does not consult the host Perl's `@INC`,
run installers or load Perl binaries.

For example, with Term::Table::Spacer installed for the local Perl,
[spacer.pl](../examples/cfperl/spacer.pl) uses its original constructor
and width method.

```sh
lib=$(perl -MTerm::Table::Spacer -e '($p = $INC{"Term/Table/Spacer.pm"}) =~ s{Term/Table/Spacer.pm$}{}; print $p')
./cfabric -I"$lib" examples/cfperl/spacer.pl
# Term::Table::Spacer width 1
```

For a `cfpkg` project, unpack the dependency under `vendor` and set
the search path in `cfabric.toml`. Run `cfpkg run` from the project root.
CFPerl packages rebuild on each invocation because imported files can
change independently of the entry script.

```toml
[profile.dev]
flags = ["-Ivendor/Term-Table/lib"]
```

### Calling C

`extern sub` and `extern struct` are CFabric extensions. The declaration
specifies the C symbol, argument types and return type. The JIT resolves
symbols in the host process. For other libraries, compile the script with
`-c` and link its object with the library or a C wrapper.

```perl
extern struct Locale {
    decimal_point: str;
    thousands_sep: str;
};
extern sub localeconv() -> ptr<Locale>;
my $locale = localeconv();
if ($locale) { print $locale->decimal_point, "\n"; }
```

Use signed or unsigned integer types from `i8` and `u8` through `i64` and
`u64`, up to the target word size. `void` is a return type. `str` is a
borrowed NUL-terminated C string. `ptr` is opaque. `ptr<Name>` permits
reading declared fields with `$p->field` or `$p->{field}`. An inline
`char name[32]` field is written `name: str[32];` and must contain a NUL
terminator before string operations.

Declarations must match the target ABI. Include preceding fields in their
C order so the compiler can calculate padding. Check returned pointers
before dereferencing them. The caller must respect the lifetime and
ownership rules of the C library. A wrong declaration can crash a program.
Use a fixed-arity C wrapper for variadic functions or structs passed by value.

### Native calls from modules

Declare `extern sub` before calling it in the same source file. Each C
symbol can be declared once per program. Other modules and the entry
script can call the Perl wrapper without seeing its extern declarations.

Modules, objects and other dynamic values support signed and unsigned
integers up to 32 bits, `str`, and `void` results. Arguments are evaluated
once from left to right. Each `str` argument is a separate NUL-terminated
copy. A returned string is copied immediately and a null pointer becomes
`undef`. Use a C adapter for output buffers or library-owned resources.
Raw pointers, extern structs and 64-bit integer declarations require the
direct IR path.

### Loopback socket example

[client.pl](../examples/cfperl/client.pl) starts a server on an ephemeral
port, connects, accepts a peer and checks the echo. Run from the repo root.

```sh
./cfabric -c -o /tmp/client.o examples/cfperl/client.pl
cc /tmp/client.o examples/cfperl/inet.c -o /tmp/client
/tmp/client
perl -Iexamples/cfperl examples/cfperl/client.pl
# Both print "echo: hello"
```

Under stock Perl, [iosocketinet.pm](../examples/cfperl/iosocketinet.pm)
loads the original `IO::Socket::INET`. Under CFPerl it implements just the
methods used here with a [POSIX adapter](../examples/cfperl/inet.c).
The adapter accepts IPv4 loopback only and reads newline-terminated text
of up to 1,023 bytes including the newline. Close each socket explicitly.

### POD and portable scripts

At the start of a line, ordinary POD directives such as `=head1` begin
documentation that CFabric skips through `=cut`. The CFabric-specific
`=begin cfabric` block lets stock Perl skip native code. Both `__END__`
and `__DATA__` stop CFabric parsing. There is no POD renderer or `DATA`
filehandle.

[extern.pl](../examples/cfperl/extern.pl) uses this pattern. The native
part calls libc, and the Perl fallback uses built-ins and the POSIX module. Both commands print
the same output.

```sh
perl examples/cfperl/extern.pl
./cfabric examples/cfperl/extern.pl
```

## Targets and limits

The parser uses bounded source slices and a per-compilation arena.
Simple programs lower directly to IR. Private scalars use local slots,
immutable integer arrays use packed literals, and hosted mutable arrays
grow on demand. The small console backends use fixed storage for up to
4,096 mutable elements per array. The DOS target writes an MZ executable.

```sh
./cfabric --target=i386-dos -o /tmp/math.exe examples/cfperl/math.pl
./cfabric --arch=8086 -o /tmp/math.com examples/cfperl/math.pl
./cfabric --arch=z80 -o /tmp/math-z80.com examples/cfperl/math.pl
```

Mixed values, hashes, objects, modules, explicit regex tests and shell capture
use CFabric's built-in C
frontend to compile native helpers. They require a hosted target and a
build with the C frontend enabled. This path keeps allocated values until
program exit. Long-running loops that construct many strings or objects
can therefore consume substantial memory. The direct IR path uses
word-sized integer division and a 1,024-byte buffer per stored concatenation.

This subset omits `eval`, multiple inheritance,
destructors, autoloading and full Perl context and coercion rules.

## Tests

```sh
make test-cfperl
CF_NO_OPT=1 python3 tests/frontends/cfperl/test_cfperl.py
```
