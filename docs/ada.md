# Ada in CFabric

Run the [one-slot mailbox](../examples/ada/mailbox.adb) with the default build.

```sh
make
./cfabric examples/ada/mailbox.adb
make test-ada
```

The producer sends the integers 1 through 1,000. The consumer prints
`Received 1000` and `Sum 500500`. Either task can start first.

## How the mailbox synchronizes

The protected object owns the slot and the flag that says whether it is full.
Only its operations can access those fields. Each entry declares when it can run.

```ada
entry Send (Value : Integer) when not Full is
begin
   Item := Value;
   Full := True;
end Send;

entry Receive (Value : out Integer) when Full is
begin
   Value := Item;
   Full := False;
   Delivered := Delivered + 1;
end Receive;
```

A second send waits until a receive empties the slot. The caller never needs to
read a flag and then race another caller to update it. Checking the barrier and
changing the state happen under the same mutex.

* Each protected object has its own mutex and condition variable. Procedures and
  entries can update private fields. Functions can read them. This implementation
  serializes readers too.
* An entry with a false barrier releases the mutex as it waits. On waking it
  reacquires the mutex and checks again. Procedures and entries wake all waiters
  before unlocking, including on an early return. Scheduling follows POSIX
  threads with no FIFO or priority guarantees.
* Each named task starts after the enclosing procedure's declarations and before
  its first statement. The procedure joins its tasks before it returns. A barrier
  that never opens can keep the program waiting indefinitely.

## Reusing a protected type

The [two-mailbox example](../examples/ada/two_mailboxes.adb) declares
`protected type Mailbox is` and implements its operations once in
`protected body Mailbox is`. The enclosing procedure creates two instances.

```ada
Requests, Replies : Mailbox;
```

The main procedure sends a number through `Requests.Send` and waits for
`Replies.Receive`. The worker reads from `Requests` and sends back twice the
number. A request cannot satisfy the reply barrier. Run
`./cfabric examples/ada/two_mailboxes.adb` to see the sum of 1,001,000 and
the two delivery counts. Only the request count includes the final stop signal.

Each instance initializes its private fields separately. Main-procedure
instances are shared with tasks and finalized after all tasks join.
Instances declared inside a task or local subprogram are local to that
invocation. Protected objects cannot be copied or assigned. Call operations
through an instance, for example `Replies.Count`.

## Scope

The experimental parser lowers through CFabric's C frontend. Select it with
`--lang=ada` or a `.adb`, `.ada` or `.ads` suffix. A reduced build uses
`make FRONTENDS="c ada" LEGACY_MICRO=0`. Builds with only legacy micro support
use the [older numeric translator](M9_ADA_FRONTEND.md), also available via
`--lang=microada`.

* Use one parameterless main procedure, local subprograms, protected types,
  single protected objects and individual tasks. Declare operations in the
  protected specification and implement them in its body. Use positional
  scalar parameters with `in`, `out` or `in out`. Functions take input
  parameters only.
* Names are case insensitive. Integer types, Natural, Positive and Boolean use
  64-bit scalar storage without Ada range or overflow checks. The subset includes
  constants, based integers, `mod`, `rem`, `and then`, `or else`, `if`/`elsif`,
  forward and reverse ranges, `while`, `loop` and `exit when`.
* Text output handles `Put`, `Put_Line`, `New_Line`, literal strings and
  concatenated scalar images. Positive integer images omit the leading space
  for compatibility with the numeric examples.
* Tasking and protected objects require a native POSIX target. Barriers use
  private state. Protected operations cannot call other subprograms or perform
  text I/O. Local subprograms and tasks cannot capture ordinary outer variables.
* Package specifications and linking separate Ada units, task types,
  protected discriminants, nested protected objects, rendezvous, exceptions
  and full Ada type checking are outside the subset. Context clauses are parsed
  without loading packages.
