# How we made a Perl grep fast

On a 223 MiB source file, `cfgrep -j 8 -n return large.txt` printed 365,160
matching lines in **19.89 ms** on an Apple M1 Max. That includes process
startup, reading the file from a warm filesystem, finding the matches,
formatting 24,311,916 bytes and writing them to a pipe. The same executable
took 89.15 ms with one worker.

The interesting part is how much of that work disappears on a line that
doesn't match. The scanner can skip thousands of bytes without constructing
a Perl string, finding every line boundary or incrementing a Perl scalar.
When a line does match, it can go straight from the read buffer into its
final output format. For a large file, several workers do this concurrently
and still produce the same byte stream as the serial loop.

`cfgrep` is the name we give the native executable built from
[examples/cfperl/grep.pl](../examples/cfperl/grep.pl). A thread-enabled
stock Perl can run the same source. The timings here measure the compiled
program. The [CFPerl manual](../docs/cfperl.md) describes the language
subset and the script's POD documents the command line.

```sh
make -j8 cfabric
work=$(mktemp -d)
./cfabric --exe -o "$work/cfgrep" examples/cfperl/grep.pl
./cfabric --exe --no-simd -o "$work/scalar" examples/cfperl/grep.pl
"$work/cfgrep" -j 8 -n '^(static|extern) ' src
"$work/cfgrep" -j 1 -c 'return' src
```

Pass `-j 8` as two arguments to the script. It controls search workers.
The `-j8` on `make` only controls compilation. `--no-simd` is a compiler flag.

For the implementation, follow the [Perl loop](#keep-the-perl-simple-enough-to-optimize)
through [discovery](#avoid-work-before-the-first-byte-of-text),
[block reads](#read-blocks-and-keep-the-bytes-alive-just-long-enough),
[matching](#search-for-candidates-before-reconstructing-lines),
[printing](#make-output-cheap-enough-to-keep-up) and
[parallel execution](#parallelize-at-the-right-level). For the numbers,
jump to [measurements](#what-we-measured) or
[reproduction instructions](#repeat-the-experiments).

## Start with the work a search actually has to do

We learned more by changing the requested output than by timing the matcher
in isolation. Consider three searches for the same literal on the same file.

| Operation | What a hit requires | Output bytes | One worker | Eight workers |
|---|---|---:|---:|---:|
| `-c return` | Find the next line, add one hit | 17 | 59.44 ms | 12.42 ms |
| `return` | Also recover the start of the line and write it with the path | 21,460,764 | 73.83 ms | 17.01 ms |
| `-n return` | Also count skipped lines and format the line number | 24,311,916 | 89.15 ms | 19.89 ms |

A better substring search helps all three. It cannot remove the extra
memory traffic, decimal conversion or synchronization that printing adds.
The same distinction applies to a tree of small files, where walking the
tree, opening files and scheduling work can dominate the time spent matching.

Our early build at `6cf494f2` had the lowest median time on all 23 directory
count searches in one comparison with bgrep and ripgrep. It still trailed
bgrep on plain and numbered output for `return`. That was the signal to
follow a matching line all the way to stdout.

## Keep the Perl simple enough to optimize

The script handles options, Git rules, path filtering and scheduling. It
keeps separate loops for counting, printing and numbered printing. Here is
the core of `print_numbered`.

```perl
my $prefix = $file . ":";
# cfperl: parallel $file_jobs
open INPUT, "<", $file or die "Cannot open file\n";
if (-B INPUT) { close INPUT; next; }
my $line = 0;
while (my $text = <INPUT>) {
    $line++;
    if ($text =~ /$pattern/) {
        chomp($text);
        print $prefix, $line, ":", $text, "\n";
        $hits++;
    }
}
close INPUT;
```

The position of `$line++` matters. Numbering advances for **every** input
record. The hit count advances once per selected record, even if the line
contains `return` twice. The prefix is constant for the file. The text dies
at the end of the iteration. Together these facts let the compiler change
the unit of work from one loop iteration per line to one scan per block.

For this script CFPerl parses Perl, generates just the required dynamic
value helpers as C in memory, then passes that source through CFabric's
own C frontend, shared intermediate representation (IR) and native backend.
The resulting executable needs no Perl interpreter. The compiler recognizes
operations on the parsed program. It never needs the name `grep.pl`.

In [mpl_dynamic.inc](../src/frontend/cfperl/mpl_dynamic.inc),
`mpl_count_loop` recognizes a read, a regex test and a supported action.
`mpl_count_file` can additionally take over a private read-only handle from
open to close. `mpl_emit_count` selects a scanner and, only when needed, a
destination for matches. The same machinery handles other Perl programs
that count, push selected records into an array, join formatted results,
print directly or enqueue complete chunks.

Some small edits change what the compiler can prove. Saving a line for later
requires stable bytes. A subroutine call might read the handle again. An
observed array cannot disappear into a private string builder. In those
cases CFPerl retains the corresponding general operations. The
`# cfperl: parallel` comment opts a recognized file loop into range splitting.
Stock Perl ignores it. The small POD section at the end of the script also
adapts worker failure handling so a stock Perl reader cannot wait forever
for a failed producer.

### What happened to boxing, type checks and bounds checks?

The hosted dynamic runtime uses a pointer-sized **signed** word, `V`.
Zero represents `undef`, an odd word encodes an immediate integer, and
aligned pointers can refer to string descriptors. CFPerl has no implicit
big integers. The general numeric path can convert through `double`.
The fast path for incrementing a tagged integer requires the result to
fit in 31 signed bits.

| Information available to the compiler | Work it can remove | Where the check stays |
|---|---|---|
| A literal or a borrowed line is a non-null string | Repeated tag tests and conversion to bytes | An arbitrary scalar may be undefined, numeric or a reference |
| A value is consumed only as a condition | Building a scalar boolean and immediately testing it | In value context `&&` and `\|\|` must return the selected operand |
| Both numeric operands are integral and one is sufficiently small | Conversion to floating point for comparisons such as `index(...) >= 0` | Two wide values can round to the same `double` |
| A private counter has a bounded initial value, test and single step | Tagging and untagging the counter on each iteration | Other writes, shadowing or possible aliases defeat the proof |
| The loop guard already checked the array index | A second bounds check on the element load | Length and storage reload each iteration because the body can resize the array |
| A flag stays unchanged throughout a read-only loop | Repeating Perl truth conversion for every line | A write anywhere in the loop cancels this optimization |
| Only the length of a concatenation is needed | Allocating and filling the concatenated string | Each operand still evaluates once |

The scanner goes further. It accumulates hits in a native word and uses a
`uint64_t` for line numbers. It applies the hit total to the Perl counter
in one operation when the tag and range allow it. The fallback preserves
the usual increment behavior. This is how the hottest loop avoids checking
a scalar on every match while the script still sees an ordinary Perl value.

Some improvements belong in the shared optimizer. Constant folding after
inlining, known-bit reasoning and loop-invariant code motion remove repeated
masks, extensions and tests. The ARM64 backend can keep invariant vector
broadcasts in registers. [Demand analysis](../src/ir/opt_demand.inc) follows
live locals across branches and loop back edges, tracks which parameter and
result words private calls actually use, and can specialize small functions
for callers needing different outputs. An unknown alias or an externally
visible calling convention limits what can be removed. The
[rules for private calls](../docs/M7_OPT_CORRECTNESS.md#demand-across-direct-calls)
apply across frontends.

One regression taught us to distinguish a value from the slot that held
it. In `my $c = $b ? ++$x : ++$x`, the chosen increment supplies both the
new `$x` and the expression result. Looking up the old read again after
writing `$x` can apply the increment twice during constant propagation.
The [optimizer](../src/ir/opt.c) now tracks the last write to each slot.
With `$x` initially zero, both `$x` and `$c` must end up as one.

## Avoid work before the first byte of text

For one explicit file, discovery ends immediately. For a directory we want
Git's idea of which files to search, including untracked files allowed by
ignore rules. Starting a Git process on every small search is expensive.

1. For a supported version 2 Git index, `load_index` reads big-endian fields
   with `read` and `unpack`. It maps each path to its one-based index position.
   Slot zero remains false for a missing lookup.
2. `walk` checks the paths actually present on disk. A tracked file goes
   into `@present` at its index position. Walking that array restores index
   order without another path hash or a sort. Deleted paths stay absent.
3. In the default mode, the first untracked candidate ends this shortcut.
   `git ls-files --cached --others --exclude-standard` resolves the ignore
   rules. With `--tracked` the script can simply skip untracked files.
   Unfamiliar index layouts, split indexes and Git path overrides also send
   discovery to Git. If Git fails, the default mode walks the directory
   and `--tracked` reports failure. `--no-ignore` requests a direct walk.

The walk skips symlinks and `.git`. It reuses the result of `-l $file` via
`-d _` and `-f _`. On Linux and macOS, CFPerl can even answer the first
test from the current `readdir` entry's type. It verifies the parent and
name and falls back to `lstat` when the type is unknown or the association
is no longer safe. Use `--files` to measure this stage separately.

## Read blocks and keep the bytes alive just long enough

The serial reader starts with a reusable 64 KiB buffer. For the private
handle sequence it reads directly from the descriptor. The `-B` check looks
for a NUL in the first 8,192 bytes of the same input. A later NUL is data.
An already-used stdio handle keeps its buffer and current position.

The reader passes complete records to the matcher. If a read ends in the
middle of a record it moves only that suffix to the front. A record that
fills the buffer makes it grow. At EOF the final record counts even without
a newline. A match can therefore straddle a read boundary without requiring
a second search on overlapping text.

Strings carry a pointer and a byte length. This preserves embedded NULs and
lets `chomp` shorten a view while a saved value retains its original length.
Read-only loops can borrow the input for an iteration. A saved line gets its
own bytes. Calls requiring a C string use per-thread scratch space for the
terminator.

Each worker has its own arena. Small allocations share pages that grow from
4 KiB to 64 KiB. Large allocations get separate pages, so a worker returning
a large string can transfer its page to the joining thread. Normal cleanup
reclaims the remaining worker pages. Avoiding a temporary in the first place
matters because many arena allocations live for the lifetime of the worker.

## Search for candidates before reconstructing lines

The common path is a **boolean** search. We need to know whether a record
matches. Captures and the exact spans of subsequent matches are irrelevant.
For an unanchored literal like `return`, `count_literal` searches a whole
block. After a hit, `finish_match` finds the next LF and resumes just past
it. Only a consumer that needs the text walks backwards to the preceding
LF. Count mode skips that walk altogether.

### Choose two informative bytes

For literals of 2 to 64 bytes, the planner assigns rough source-text
frequency weights to the bytes. It prefers two uncommon positions, favoring
distance on ties. For `return` it selects `r` at offset 0 and `u` at offset 3.
A candidate at position `i` has to pass both tests.

```text
needle       r e t u r n
offset       0 1 2 3 4 5
probe        ^     ^

candidate[i] = (input[i] == 'r') AND (input[i + 3] == 'u')
```

This turns one substring problem into two contiguous byte streams. A hit
on `rXXuXX` still fails the full comparison. Even a bad frequency estimate
can only cost time. Both loads stay inside the readable span and every
candidate has room for the entire needle.

* ARM64 NEON and x86-64 SSE2 process four groups of 16 candidate starts.
  ARM64 weights the comparison bytes, uses pairwise adds and narrows
  the result to one bit per position. A trailing-zero count yields the
  first position, or 64 on a miss. SSE2 selects the first position only
  on a hit. A 16-position loop handles shorter spans.
* Little-endian scalar code can still check eight offsets per machine word.
  XOR each load with its repeated probe byte and OR the two results. A zero
  byte identifies a candidate. The first marked byte is sufficient.
* One-byte searches use `memchr`. Long needles, short tails and repeated
  collisions can use `memmem`. Four failed verifications in fewer than
  128 bytes are a reason to abandon the two-probe loop for that span.

In the M1 disassembly, each pair of `cmeq.16b` comparisons feeds an
`and.16b`. A second AND assigns a distinct bit to each of eight lanes.
Two levels of `addp.16b` collect groups of four bits. The groups alternate
between the high and low nibbles, so `shrn #4` packs them in input order.
The same `rbit` and `clz` sequence handles hits and misses.

### Use the pattern's structure

[re_dfa.h](../src/frontend/re_dfa.h) compiles byte patterns and derives
search plans. The frontend owns Perl's record and final-newline semantics.

| Pattern | What the scanner can do |
|---|---|
| `^static ` | Check the first record separately, then search for LF followed by `s` and verify the whole prefix |
| `\.c$` | Search for `c` followed by LF and check the suffix, including a separate test at an unterminated EOF |
| `^(static\|extern) ` | Probe LF followed by either `s` or `e`, then verify the candidate record with the DFA |
| `^OK$` | Check both boundaries and the literal bytes |
| `cf_re_[a-z]+` | Look for a mandatory run of bytes, then run the full matcher only on candidate records |
| `[a-z]+->[a-z]+` | Find `->` and check its immediate neighbors against precomputed byte classes |
| `ms=[89]` | Filter on either `=8` or `=9` when the field name is common |
| `(TODO\|FIXME\|HACK\|XXX)` | Probe two common offsets across up to four mandatory prefixes in parallel |
| `^a.*[;}]$` | Once the wildcard loop is active, the last byte decides whether the line ends in a delimiter |

A required substring must occur on **every** accepting path. In
`a(x)?b`, both `a` and `b` are mandatory, but searching only for `ab` would
lose `axb`. The planner extends a key only along an unambiguous mandatory
successor. For a suffix such as `^a.*[;}] *$`, a final semicolon is decisive
once the wildcard is active. A trailing space still needs the full matcher.
The planner checks agreement across the relevant automaton states before
allowing a shortcut.

Filters can backfire. If the first 128 candidate records finish within
the first 8,192 bytes, the mandatory-key path switches to ordinary record
matching for the rest of that block. This avoids paying for a search plus
a backwards walk on almost every line. Conversely, a long line with a
false prefix need not stay in the slower matcher. Once the automaton
returns to its initial state, no partial match survives and vector prefix
search can resume immediately.

### Compile the regex once and choose its representation

A pattern written directly in the script can produce a bounded matcher at
compile time. Identical patterns with the same flags and input representation
share code. Small unanchored deterministic finite automata (DFAs) can store
precomputed 16-bit row offsets, with the high bit indicating acceptance.
`--density` favors compact tables and also disables CFPerl's vector
search path. Keep it off when isolating the effect of `--no-simd`.

The command-line pattern in `grep.pl` arrives at runtime. A plain literal
can borrow the argument bytes. Escaped literals can be decoded once. A site
allocates the 32 KiB transition table only when needed. For a dynamic DFA
the compiler expands the alphabet in the already reserved storage, from
the last row backwards. Each transition can then index directly by state
and input byte, eliminating a dependent lookup of the byte's class.

Short fixed alternatives can also fit in a 32-bit **Shift-And** state.
Each byte has a mask of the pattern positions it can satisfy. This update
advances every partial match and introduces new starts in one step.

```text
state = ((state << 1) OR starts) AND mask[byte]
matched = (state AND ends) != 0
```

For `(return|break|continue)[ ;]` the vector prefix plan can take priority
over Shift-And. The scalar build may choose a different algorithm. The
block-wide Shift-And loop requires LF to reset the state. Patterns that can
consume LF need record boundaries to preserve Perl's input semantics.

A worker can inherit an immutable plan compiled by its parent. The bytes
and case-folding flag must agree. Changed arguments use a local per-site
cache. No mutex is needed in the matcher. An unsuccessful speculative
compile must also preserve when an error is visible. An empty or skipped
binary file never evaluates the regex in the original loop.

## Make output cheap enough to keep up

Early versions built an array of fragments and returned `join("", @out)`.
For a private array whose elements are never observed independently,
CFPerl can write the fragments directly into one growing buffer. Ordinary
`.=` can also reuse spare capacity from the latest append. Saved prefixes
retain their original lengths. Appending to an older prefix after the
buffer has advanced starts a separate result.

Those tricks help when a caller genuinely needs one string. A caller that
only prints it can release the bytes much earlier. At `-j 1` we compared
two revisions on the same numbered `return` search with a pipe for stdout.

| Revision | Output strategy | Wall time | Peak RSS |
|---|---|---:|---:|
| `6cf494f2` | Retain the large result | 74.31 ms | 27.08 MiB |
| `7f0e5cae` | Stream through a reusable block | 69.87 ms | 1.89 MiB |

This was a separate experiment during development. The clearest gain was
in memory. Keeping all 24 MB of output alive had cost much more than the
read buffer. Flushing **every line** would instead multiply calls into the
output library. The direct path fills a reusable 64 KiB block, flushes when
the next record won't fit and drains the remainder at the end of the file.
An oversized record bypasses the block. The input already holds its bytes.

### Number only the lines we print

Suppose the previous match was line 40. The scanner finds the next match
after skipping three LF bytes. It adds three plus one and emits `44:`.
The cursor now points just past that record. At a block boundary it also
accounts for the skipped tail. No decimal digits are generated for a miss.

* `count_lf` counts 64 bytes, then 16, then eight, then individual bytes.
  On ARM64 a matching byte from `cmeq` is all ones. Adding four masks,
  reducing with `addv` and negating the low byte gives a count from 0 to 64.
* The eight-byte fallback needs an **exact** mask. A subtraction-based
  zero-byte test can borrow into a neighboring lane. That is harmless for
  finding the first candidate on little-endian machines, but it can invent
  a second LF when counting or searching backwards. Masking the high bits
  before addition prevents carries between lanes. LF followed by vertical
  tab is a useful regression case.
* The formatter builds the number backwards in a local array, dividing by
  100 and copying digit pairs from a `00` through `99` table. It appends the
  colon there too. No general-purpose number formatting runs per hit.
* For path prefixes of 16 to 32 bytes, two fixed 16-byte copies cover the
  head and tail. They can overlap in the destination because they write the
  same bytes there. Short number fields use the same trick with two- or
  four-byte copies. Both loads stay inside the source.

The implementation of the scanner, formatter and queues lives in
[mpl_values.inc](../src/frontend/cfperl/mpl_values.inc). The byte search
and count builtins are lowered in the
[C frontend](../src/frontend/c/c_synth_expr.inc), so they are usable
outside Perl as well.

## Parallelize at the right level

Looking at bgrep helped explain an initially puzzling result. We could
beat it on a tree and still lose on a single large file. In the Blood tree,
`apps/bgrep/file/pread_par.blood` splits a large file into independent
reads, and `apps/bgrep/walk/reorder_sink.blood` handles ordered directory
output. A pool that only distributes filenames gives one worker all the
work on a single file. We needed two different ways to divide the input.

| Input and mode | Default worker limit | How work is assigned |
|---|---:|---|
| Several files, counts | 12 | Take the next file from a shared queue |
| Several files, plain or numbered text | 8 | Take a file and its reply queue together |
| One eligible large file | 8 | Scan independent file ranges |
| `-l`, `-q`, `-v`, `-i` or `-F` | 1 | Use the general serial loop |

`-j 0` selects defaults. An explicit limit is 1 through 32. The script caps
file workers at the number of files. It enables range splitting only for
a single candidate, avoiding a second worker pool per file. A search for a
literal like `return` already gets the literal fast path in normal regex
mode. Adding `-F` changes the script's execution path.

### Many files, one ordered stream

The script uses `threads` and `Thread::Queue`. Fixed batches used to leave
a worker with a long file finishing alone. Now each idle worker dequeues
two items atomically, a destination and a path. This prevents a second
worker from taking the path that belongs to the first worker's destination.

Counts are small. Each nonempty result travels with its file index and the
parent prints the results in order after joining. For text, waiting for all
workers to finish would retain the entire output. Instead, the parent
drains a window of reply queues in discovery order while other workers
continue scanning.

```text
discovery order     A             B             C
worker results      A1 A2 end     B1 end        end
stdout              A1 A2         B1
```

Even if B finishes first, its bytes wait for A. An empty or binary file
still sends `undef` as its end marker. The reader can reuse that queue for
another path only after consuming the marker. It drains bounded queues
**before joining**. Joining first could leave the reader waiting for a
worker that is itself waiting for free queue space.

Three details keep this practical.

* A chunk ends on the first complete line reaching 64 KiB, or at EOF.
  The compiler recognizes the private append, length check, enqueue and
  reset. It writes the crossing record straight into the final message.
  A print-only consumer can release that message immediately. A consumer
  saving the scalar must keep its bytes alive.
* The window holds `min(files, 32 × jobs, 512)` files. Each gets
  `min(256, floor(1024 / window))` slots. For 598 files and eight workers
  this gives 256 queues with four slots each. At 64 KiB per chunk that
  targets 64 MiB of queued text. Long records can cross the threshold and
  workers also have private buffers, so total memory use can exceed that target.
* The producer closes the work queue as soon as the last job is enqueued.
  Idle workers can then exit while the reader drains the final results.
  When one batch can satisfy one of several equivalent waiters, the queue
  signals one waiter to avoid waking the whole pool.

A slow first file can still stall later producers. That backpressure limits
memory growth. Sharing the slot budget lets a few large files run further
ahead without giving hundreds of files the same allowance.

### One large file, two independent handoffs

For a private regular file of at least 2 MiB on 64-bit Linux or macOS,
the native loop can use up to one worker per whole MiB, including the
calling thread. The binary probe runs once. Workers share the open
descriptor and immutable pattern. Linux defaults to a shared read-only
mapping. macOS defaults to `pread` with a reusable buffer per worker.
Set `CFPERL_MMAP=1` to request mapping or `CFPERL_MMAP=0` to force
buffered reads. A failed mapping falls back to buffered reads.
For printing with three workers the assignments are `0,3,6…`, `1,4,7…` and
`2,5,8…`. The file needs to remain stable during the scan.

Counting uses 512 KiB ranges. Buffered macOS scans double that size
when the file has at least 4 MiB per worker. After its first range, each worker takes
the next unclaimed range with one relaxed atomic addition. This balances
uneven match costs and different core speeds. Workers keep local counts and combine them
at join, avoiding an atomic update per match. Printing uses 1 MiB ranges
to amortize the coordination cost and a reusable 2 MiB output block per
worker.

**Who owns a line split by a boundary?** In a mapping, the worker
whose range contains the first byte owns the line. It scans past its
range through the next LF or EOF. The next worker skips the partial
line within its own bounds. Ranges entirely inside a line are empty.
The buffered fallback in [record_ranges.h](../src/frontend/record_ranges.h)
moves every interior cut through the first LF at or after the cut,
with a 4 KiB lookahead. Both approaches preserve whole records.

Numbering and printing have different dependencies. In `print_range`, each
worker counts its own records, including a final unterminated one. It
receives the number of preceding records, immediately passes the new
cumulative count to the next worker, then searches and formats its range.
This extra counting pass lets the next worker start formatting before the
current one finishes printing.

| Range | Input records | Base received | Base passed on | Local matches | Global numbers emitted |
|---|---:|---:|---:|---|---|
| A | 100 | 0 | 100 | 2, 98 | 2, 98 |
| B | 60 | 100 | 160 | none | none |
| C | 40 | 160 | 200 | 1, 17 | 161, 177 |

A separate turn controls stdout. A worker waits only when it needs its
first write. It keeps the turn through every flush for that range. Even B,
which prints nothing, must receive and pass the turn. Otherwise C would
wait forever. Each turn has one producer and one consumer. A worker
can take a ready turn with an acquire load. Otherwise it registers
as waiting and rechecks under the mutex before sleeping. The producer
signals the condition variable only if it saw a registered waiter.

## What we measured

These are historical measurements of `grep.pl` at `1023af4c` on macOS,
Apple M1 Max, ARM64. The reference executables were ripgrep 16.0.0 and
bgrep 0.1.9. Only cfgrep was built twice. Both cfgrep binaries were reused
for the one- and eight-worker comparisons.

The fixed corpus was the 598 tracked files under `src/` at `feff4ab5`,
19,521,342 bytes. The large file repeats their concatenation plus one LF
twelve times. It has 5,405,004 records. `return` selects 30,430 lines in
the tree and 365,160 in the large file.

### Median elapsed milliseconds with `-j 8`

| Search | rg | bgrep | cfgrep | cfgrep `--no-simd` | cfgrep speedup over its own `-j 1` |
|---|---:|---:|---:|---:|---:|
| Large file, count | 63.51 | 14.72 | **12.42** | 13.05 | 4.79× |
| Large file, print | 88.45 | 59.68 | **17.01** | 17.80 | 4.34× |
| Large file, numbered | 123.50 | 80.39 | **19.89** | 34.80 | 4.48× |
| Tree, count | 15.58 | 8.45 | **8.04** | 8.14 | 2.11× |
| Tree, print | 12.43 | 8.32 | **8.04** | 8.08 | 2.20× |
| Tree, numbered | 12.20 | 8.33 | **8.17** | 8.50 | 2.36× |
| Large file, numbered prefix | 84.28 | 83.49 | **14.12** | 33.10 | 3.68× |
| Large file, numbered alternatives | 190.62 | 78.29 | **26.69** | 83.12 | 5.11× |

The first six searches use `return`. The last two use `^static ` (with a
space) and `(return|break|continue)[ ;]`. The small tree differences could
be scheduling noise. On the large file, disabling SIMD costs little for
plain printing but more than triples the time for numbered alternatives.
That comparison includes the choice of search plan as well as instruction
selection.

### Where the time went on the large numbered literal search

| Tool | Jobs | Wall ms | CPU ms | CPU use | Peak RSS MiB | Instructions, millions | Cycles, millions |
|---|---:|---:|---:|---:|---:|---:|---:|
| rg | 1 | 122.73 | 121.50 | 99% | 4.64 | 1,000.7 | 297.3 |
| bgrep | 1 | 107.74 | 103.52 | 96% | 5.52 | 546.9 | 253.4 |
| cfgrep | 1 | 89.15 | 88.30 | 99% | 1.88 | 567.5 | 216.0 |
| cfgrep `--no-simd` | 1 | 149.89 | 148.63 | 99% | 1.89 | 1,518.8 | 363.7 |
| rg | 8 | 123.50 | 122.32 | 99% | 4.61 | 1,001.1 | 299.3 |
| bgrep | 8 | 80.39 | 158.46 | 198% | 6.94 | 735.1 | 387.8 |
| cfgrep | 8 | 19.89 | 107.20 | 537% | 11.56 | 637.8 | 260.7 |
| cfgrep `--no-simd` | 8 | 34.80 | 228.13 | 649% | 11.58 | 2,325.2 | 552.9 |

With one worker, cfgrep executed slightly more instructions than bgrep
but used fewer cycles. With eight jobs, the gap in elapsed time widened
from 1.21× to 4.04×. At 537% CPU, cfgrep averaged about 5.4 busy cores.
Its 4.48× speedup over its own single-worker run cost extra aggregate CPU
time and resident memory. The scalar build occupied more cores for longer.
Worker limits, CPU time and wall time answer different questions.

We also sampled L1 data cache misses with Instruments during an **earlier**
single-worker count of the keyword alternatives at `6cf494f2`. One trace
per executable gave about 1.46 million user-mode L1D load misses for
cfgrep, 1.58 million for the scalar build, 1.55 million for bgrep and
2.59 million for rg. The cfgrep traces had a sampling-period warning and
total accesses were unavailable. These counts cannot establish a miss
rate or explain the later parallel timings. The useful clue was that the
two cfgrep builds had fairly similar load misses while the scalar build
spent about five times as many user cycles. That pointed us back to the
instructions executed per input byte.

### How to read the measurements

* We used a warm filesystem, `LC_ALL=C`, `BGREP_NO_CACHE=1` and
  `--no-config -H` for both reference programs. All programs printed paths.
* A launcher measured process startup through exit. A parent drained the
  pipe in 64 KiB reads. Compilation and terminal rendering are outside
  the timings. CPU time sums user and system time across threads. Peak
  resident set size (RSS) excludes the reader.
* We rotated tool order, discarded five warmups and took 15 timed samples
  per large-file search and 30 per tree search. Each metric is a separate
  median. The one- and eight-worker batches ran at different times.
* Single-file output agreed byte for byte. Directory comparisons sorted
  records with duplicates retained because traversal order can vary between
  tools. We also compared cfgrep's original output order across worker
  counts and builds. Sorting alone would hide a broken handoff.

## Repeat the experiments

From the cfgrep repository root, the [benchmark](https://github.com/cfabricorg/cfgrep/blob/main/bench/benchmark_cfperl_grep.py)
makes a temporary Git repository from the **current** tracked CFabric source tree.
Put `rg` and `bgrep` on `PATH` to include them. These commands exercise
different parts of the implementation.

```sh
python3 bench/benchmark_cfperl_grep.py --compare-simd --memory --runs 30
python3 bench/benchmark_cfperl_grep.py --native --complex --lines --memory --runs 30
python3 bench/benchmark_cfperl_grep.py --large-file --numbers --memory --runs 15
python3 bench/benchmark_cfperl_grep.py --compare-flags --memory --runs 15
python3 bench/profile_cfperl_grep.py
```

The benchmark uses one warmup and the tools' default job limits.
`--large-file` adds a serial cfgrep run and checks exact output order.
The [profiler](https://github.com/cfabricorg/cfgrep/blob/main/bench/profile_cfperl_grep.py) measures discovery, open
and close, binary probing, reading all lines and matching with constant
and runtime patterns. These probes are most useful for identifying which
stage to investigate next.

For the **historical input and fixed worker limits**, use the `work`
directory and binaries from the opening example. This requires the Git
history containing `feff4ab5`. The extra LF after each copy is intentional.

```sh
git archive feff4ab5 src | tar -xf - -C "$work"
git -C "$work" init -q
git -C "$work" add -f src
(
    cd "$work" || exit 1
    python3 - <<'PY'
from pathlib import Path
from subprocess import check_output
paths = check_output(["git", "ls-files", "-z", "src"]).split(b"\0")
block = b"".join(Path(p.decode()).read_bytes() for p in paths if p) + b"\n"
with open("large.txt", "wb") as out:
    for _ in range(12):
        out.write(block)
PY
    export LC_ALL=C BGREP_NO_CACHE=1
    ./cfgrep -j 1 -n return large.txt > serial
    ./cfgrep -j 8 -n return large.txt > parallel
    ./scalar -j 8 -n return large.txt > scalar.out
    rg --no-config -H -j 8 -n return large.txt > rg.out
    bgrep --no-config -H -j 8 -n return large.txt > bgrep.out
    cmp serial parallel && cmp serial scalar.out &&
        cmp serial rg.out && cmp serial bgrep.out && wc -lc serial
)
```

The check should report `365160` lines and `24311916` bytes. Those files
are for verification. For timing, drain stdout through a pipe and keep
the reader identical across runs. Writing to a terminal, redirecting to
a file and discarding output in `/dev/null` exercise different costs.

### Check the machine code and the flags

On macOS ARM64, inspect the two binaries from the opening example.

```sh
otool -tv "$work/cfgrep" | grep -E 'cmeq|addv|shrn'
otool -tv "$work/scalar" | grep -E 'cmeq|addv|shrn'
```

The scalar build should have no matches for these NEON operations. Read
the surrounding instructions too. Look for constant broadcasts inside the
loop, register spills, calls on the miss path and branches that execute
once per candidate. Count the bytes advanced per iteration before comparing
two instruction sequences.

* [`--no-simd`](../docs/architecture.md#scalar-code-generation) disables
  CFabric's native packed vector operations and auto-vectorization.
  Scalar floating-point ABI operations, handwritten assembly and linked
  libraries can still use the platform's vector registers. A libc routine
  such as `memchr` may have its own optimized implementation.
* [`--syscalls`](../docs/linker.md#experimental-inline-syscalls) inlines
  eligible direct calls on supported Linux and macOS targets. The macOS
  runs here used libc. On both systems, inlined file operations return
  `-1` on error without setting `errno`.
* [`--no-free`](../docs/linker.md#omitting-free-in-short-lived-programs)
  can save teardown work in a short-lived process. It also retains worker
  allocations and consumed queue messages. A bounded queue alone can no
  longer bound the memory retained by a long stream. We left it off.

## What to protect when changing the code

Run `python3 tests/test_cfgrep.py` from cfgrep. The [regression suite](https://github.com/cfabricorg/cfgrep/blob/main/tests/test_cfgrep.py)
covers the cases that made these optimizations subtle. In particular,
compare the original bytes at one and several workers for a line crossing
multiple ranges, a missing final LF, a range with no hits, a range that
flushes several times, NULs on either side of the binary probe boundary,
and a queue window that wraps. Exercise collisions at every vector offset
and both dense and sparse matches. A count alone cannot detect a missing
prefix, a duplicate followed by an omission, or a wrong line number.

The script is a source-search tool with a defined subset of Perl behavior.
CFPerl matches bytes, folds ASCII for `-i` and supports boolean regex tests
without captures, backreferences or counted repetition. The script does
not read `.rgignore` and its Git fallback cannot decode all quoted
filenames. Compare tools on a shared set of inputs and semantics first.

The most useful question throughout this work was **what does the caller
actually need to observe?** A count needs no output string. A rejected
block needs no line objects. A later range needs the preceding line count
long before it needs permission to write. Each of those observations
removed work from a hot path while leaving a simple Perl loop as the
reference for correctness.
