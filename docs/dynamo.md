# DYNAMO frontend

CFabric reads DYNAMO II/III system-dynamics decks (`.dyn`, `.dynamo`,
`--lang=dynamo`, alias `bynamo`) and lowers them to C99, which then goes
through the regular CFabric pipeline (JIT by default, or any native target with
`-o`).

```sh
./cfabric examples/dynamo/world2.dyn
./cfabric examples/dynamo/epidemic.dyn
./cfabric --dynamo-run=STANDARD examples/dynamo/runs/standard.dyn
```

## The language

A DYNAMO deck is a list of equation cards, one statement per line. The first
field is the card type, the rest is the statement:

| Card | Meaning |
| :--- | :--- |
| `L` | level (state) equation, integrated with `DT` |
| `R` | rate equation, valid at `.JK`/`.KL` |
| `A` | auxiliary equation |
| `S` | supplementary equation |
| `C` | constant |
| `N` | initial value |
| `T` | table definition (`T NAME=v1/v2/...`) |
| `SPEC` | run parameters (`DT`, `LENGTH`, `PRTPER`, `PLTPER`, ...) |
| `PRINT` | printed table of selected variables |
| `PLOT` | plot specification |
| `RUN` | execute the current model and give it a name |
| `EDIT` | reopen a named model for replacement/addition |
| `NOTE`, `*` | comment / title |
| `X` | continuation of the previous card |

Time notation is the classic one: `.J` (previous), `.K` (current),
`.JK`/`.KL` (rate over the interval). Names are case-insensitive and the
input is uppercased, as on the old line-oriented machines.

Levels are integrated with Euler steps:

```
L     P.K=P.J+(DT)(BR.JK-DR.JK)
```

Each epoch evaluates auxiliaries and rates in dependency order, then prints
and plots, clones the current state to the previous state, advances `TIME`
and integrates levels. `RUN` snapshots the model, `EDIT NAME` restores it, and
later cards replace (same name and card type) or add equations. This is what
lets the World3 deck describe ~30 scenarios in one file.

### Functions

`SQRT`, `SIN`, `COS`, `EXP`, `LOG`/`LOGN`, `LOG10`, `ABS`, `MAX`, `MIN`,
`CLIP(a,b,x,y)`, `SWITCH(a,b,x)`, `STEP`, `RAMP`, `PULSE`, `NOISE`, `NORM`,
`TABLE`, `TABHL`, `TABXT`, `TABPL`, `SMOOTH`, `DELAY1`, `DELAY3`, `DLINF3`.

`TABLE`/`TABHL` clamp outside the table range, `TABXT` extrapolates linearly,
and `TABPL` currently interpolates linearly as well (documented limitation).
Delay functions keep per-call-site state in the generated C.

## Output

Printed tables follow the classic DYNAMO line-printer layout: one column per
variable, a scale row (`E+01`, ...), and values scaled to that row.

- `PRINT` selects the variables of a print job.
- If a run has no `PRINT` card, the variables of its `PLOT` cards are printed.
- `CF_DYNAMO_CSV=1` switches to semicolon-separated CSV with full precision
  (used by the differential tests).

## Extensions for big decks

The World3 deck is ~600 lines and expands to far more IR than a single
program can hold, so runs can be compiled separately:

- `--dynamo-run=NAME` (frontend option) compiles only matching runs. An exact
  run name wins; otherwise it is a case-insensitive substring match.
- `SELECT <name>` card: same selection, but from inside the deck.
- `INCLUDE <path>` card: textually include another deck, resolved relative
  to the including file (case-insensitive fallback).

`examples/dynamo/world3-pkg/` is a cfpkg package with one binary per World3
run, each a two-line stub (`SELECT` + `INCLUDE`):

```sh
cd examples/dynamo/world3-pkg
../../../cfpkg run --bin standard --cfabric ../../../cfabric
```

## Sources and recovery notes

The language reference was recovered from:

- The DYNAMO User's Manual (2nd ed., MIT Press 1963) by Alexander L. Pugh
  III - the authoritative statement/function/print reference.
- The scanned *System Dynamics '91* paper on BYNAMO, a BASIC
  re-implementation of DYNAMO on the PC-9800 (the same scan also contains an
  unrelated paper on robust stability algorithms).
- The original World2 and World3 decks from the public
  [bfix/dynamo](https://github.com/bfix/dynamo) collection, checked in as
  `examples/dynamo/world2.dyn` and `examples/dynamo/world3.dyn`.

The `bfix/dynamo` Go interpreter (AGPL-3.0) is used **only as an external test
oracle**; no code from it is included in CFabric (MIT).

## Verification and known limitations

`make test-dynamo` checks the epidemic model against an independent Euler
simulation and World2 against golden values. `dynamo_oracle_diff.py` runs the
same decks through the bfix interpreter when `BFX_DYNAMO` points at it:

- World2: matches to the printed 6-decimal precision (max relative error
  ~1e-6 over all printed quantities).
- World3: run structure and row counts match for all 33 runs. The STANDARD
  run tracks the oracle within a few percent for population, capital, food and
  resources, with a worst relative difference of ~48% on `PPOLX` during the
  first years. Policy runs that drive quantities near zero can
  differ by orders of magnitude in relative terms.

  The residual difference comes from initialization of delayed variables
  (`SMOOTH`/`DELAY3`) whose circular initial values the Go oracle resolves on
  demand through its `Initial` fallback; matching it exactly would need a lazy
  initializer. World3 is also known to be sensitive to tiny perturbations.

Not supported yet: array subscripts and `Z(...)` arrays, `MACRO`/`MEND`,
`SAVE`-style interactive commands, `DELAYP`, and the BASIC-style BYNAMO card
format from the scanned paper (`*Z.CONST` sections, line numbers, `FNTABL`,
`FNSTP`).
