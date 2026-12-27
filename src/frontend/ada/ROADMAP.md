# Ada frontend roadmap

This checklist tracks [`--lang=ada`](ada.c). The legacy `--lang=microada`
translator is separate. A checked box covers only the behavior named on that
line. Keep broader language features open until their semantics are implemented
and covered by regression tests.

The [two-mailbox example](../../../examples/ada/two_mailboxes.adb) uses two
instances of one protected type. Each has its own state and condition variable.
Callers compete for the mutex after a broadcast. FIFO entry servicing remains open.

## Protected state and synchronization

- [x] Single protected objects with a specification and body
- [x] Private scalar fields initialized before task activation
- [x] Rejection of external access to private fields
- [x] Protected procedures with exclusive access
- [x] Protected functions with read-only access to fields and serialized readers
- [x] Entry barriers over private state using `when`
- [x] Per-object mutex and condition variable with barrier rechecks after wakeup
- [x] Unlock and wake waiting callers on early return from a procedure or entry
- [ ] Full conformance checks between operation declarations and bodies
- [x] Protected type declarations and bodies
- [x] Independent private state, locks and condition variables for each instance
- [x] Grouped declarations and fresh local instances on each invocation
- [x] Rejection of protected object copies and calls through a type name
- [ ] Protected discriminants for per-instance configuration
- [ ] Private operations and internal calls without reacquiring the lock
- [ ] Concurrent readers for protected functions
- [ ] Entry queues with FIFO ordering and barrier servicing before lock release
- [ ] Entry families and the `'Count` attribute
- [ ] `requeue` and `requeue ... with abort`
- [ ] Detection of potentially blocking operations inside protected actions
- [ ] Exception-safe lock release and entry servicing
- [ ] Priority ceiling locking

## Tasks and rendezvous

- [x] Single named tasks with separate task bodies on native POSIX targets
- [x] Task activation before the main statement sequence
- [x] Joining dependent tasks when the main procedure returns
- [ ] Task types and multiple task instances
- [ ] Task discriminants and arrays of tasks
- [ ] Nested task masters and completion at scope exit
- [ ] Task entries and rendezvous with `accept`
- [ ] Selective accept with guards and `terminate` alternatives
- [ ] Conditional entry calls with `select ... else`
- [ ] Timed entry calls and cancellation of queued calls
- [ ] Relative `delay` and absolute `delay until`
- [ ] Task activation failures and `Tasking_Error`
- [ ] Task identity, `'Callable` and `'Terminated`
- [ ] Task abort and asynchronous transfer of control

## Scalar types and expressions

- [x] Integer and Boolean expressions using 64-bit scalar storage
- [x] Scalar variables, constants and grouped declarations
- [x] Decimal and based integer literals with digit separators
- [x] Arithmetic, comparisons, `mod` and `rem`
- [x] Boolean operators and short-circuit `and then` and `or else`
- [ ] Distinct types, derived types and explicit conversions
- [ ] Boolean condition checks and assignment compatibility
- [ ] Constrained subtypes and range checks for `Natural` and `Positive`
- [ ] Signed integer types with declared ranges
- [ ] Modular integer types and wraparound arithmetic
- [ ] Enumeration types, character literals and ordinal attributes
- [ ] Floating-point types and real literals
- [ ] Ordinary and decimal fixed-point types
- [ ] Exponentiation and `abs`
- [ ] Membership tests with `in` and `not in`
- [ ] Static expression evaluation and compile-time constraint diagnostics
- [ ] Overflow, division-by-zero and conversion checks

## Composite types and storage

- [ ] Constrained arrays with arbitrary lower bounds
- [ ] Unconstrained arrays and bounds passed to subprograms
- [ ] Multidimensional arrays, slices and index checks
- [ ] `'First`, `'Last`, `'Range` and `'Length`
- [ ] Strings as arrays of characters
- [ ] Records and component selection
- [ ] Positional and named aggregates with `others`
- [ ] Discriminants and variant records
- [ ] Limited types and restrictions on copying protected objects
- [ ] Access types, allocators and accessibility checks
- [ ] Controlled types and finalization
- [ ] Representation clauses, alignment and packed layouts

## Statements and subprograms

- [x] Parameterless main procedure and local noncapturing subprograms
- [x] Positional scalar parameters with `in`, `out` and `in out`
- [x] Recursive functions and explicit returns
- [x] `if`, `elsif`, `else` and `null`
- [x] Plain loops, `while`, forward and reverse integer ranges, `exit when`
- [ ] `case` statements and expressions
- [ ] Named loops and labeled exits
- [ ] Block statements with local declarations
- [ ] Nested subprograms that capture enclosing variables
- [ ] Forward declarations and mutually recursive subprograms
- [ ] Named arguments and default parameter values
- [ ] Parameter passing by copy and by reference according to type
- [ ] Subprogram and operator overloading
- [ ] Function return-path validation
- [ ] Expression functions and conditional expressions

## Packages, generics and dispatch

- [x] Parsing of `with` and `use` context clauses without loading units
- [ ] Package specifications, bodies and private parts
- [ ] Visibility, selected names and `use type`
- [ ] Separate compilation of specifications and bodies
- [ ] Dependency resolution and elaboration order
- [ ] Child units and renaming declarations
- [ ] Generic formal types, objects and subprograms
- [ ] Generic package and subprogram instantiation
- [ ] Tagged types, extensions and overriding
- [ ] Class-wide types, interfaces and dynamic dispatch

## Exceptions and contracts

- [ ] Exception declarations and `raise`
- [ ] Handlers, propagation and re-raising
- [ ] `Constraint_Error` for failed runtime checks
- [ ] `pragma Assert` and assertion policies
- [ ] Preconditions and postconditions with `'Old` and `'Result`
- [ ] Type invariants and subtype predicates
- [ ] Loop invariants and variants
- [ ] SPARK-style `Global` and `Depends` checks for shared state

## Runtime and interoperability

- [x] Basic `Put`, `Put_Line` and `New_Line` output
- [x] Literal strings and concatenated scalar images in output calls
- [ ] Standard scalar `'Image` formatting and `'Value` parsing
- [ ] Text input and file handling
- [ ] `Ada.Real_Time` clocks and time spans
- [ ] `Interfaces.C`, imported routines and exported symbols
- [ ] Atomic and volatile objects
- [ ] Ravenscar profile restrictions and diagnostics

## Compiler architecture

- [x] File detection for `.adb`, `.ads` and `.ada` and explicit `--lang=ada`
- [x] Case-insensitive tokenization, comments and multiline statements
- [x] Source-line diagnostics for parser errors
- [x] C lowering through CFabric's existing compiler pipeline
- [ ] Separate lexer and parser with source spans
- [ ] Abstract syntax tree for declarations, statements and expressions
- [ ] Scoped name resolution and overload candidate selection
- [ ] Semantic analysis with typed expressions and explicit checks
- [ ] Direct lowering of typed Ada programs to CFabric IR
- [ ] Source locations for diagnostics and debugging across lowering
- [ ] Error recovery and multiple diagnostics per compilation unit

## Verification

Run `make test-ada` from the repository root. See the [Ada guide](../../../docs/ada.md)
for build options and the [regression suite](../../../tests/frontends/ada/test_ada.py)
for executable examples.

- [x] Mailbox handoff under JIT and repeated native executable runs
- [x] Concurrent counter updates with a guarded completion entry
- [x] Grouped private field initialization and dependent initializers
- [x] Rejection of private access, protected function writes and invalid barriers
- [x] Two independent mailbox instances with blocked receivers
- [ ] Multiple waiting callers, competing barriers and queue ordering
- [ ] Timeout, cancellation and exception paths without stranded waiters
- [ ] Compile-fail tests for incompatible types and invalid parameter modes
- [ ] Differential tests against GNAT for supported standard Ada programs
- [ ] Track applicable Ada Conformity Assessment Test Suite (ACATS) cases
