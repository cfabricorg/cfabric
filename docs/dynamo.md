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

## A little history

DYNAMO - from **DYNA**mic **MO**dels - is the simulation language Jay W.
Forrester and the MIT computation group built in the late 1950s for
*Industrial Dynamics* (1961), the book that founded system dynamics. It
expresses a system as stocks (levels), flows (rates) and auxiliaries
integrated in discrete time steps, which is exactly the notation still taught
today. The 1963 second edition of Alexander L. Pugh III's *DYNAMO User's
Manual* documents the version recovered here.

DYNAMO spread far beyond its first audience: it powered Forrester's *Urban
Dynamics* (1969), the World2 model behind *World Dynamics* (1971), and World3,
the model in *The Limits to Growth* (1972) and *The Dynamics of Growth in a
Finite World* (1974). Dialects multiplied over the years - DYNAMO II, DYNAMO
III, DYNAMO II/370, micro-DYNAMO on personal computers (the scanned System
Dynamics '91 paper in this project documents BYNAMO, a BASIC rewrite for the
PC-9800) - and graphical successors such as Stella, iThink and Vensim later
replaced the card-deck workflow. The old decks survive, which is why a
compiler that can still read and run them is useful.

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
- Every `PLOT` statement also renders an SVG chart, written to the working
  directory as `dynamo_<run>_<n>.svg`: one panel per scale group, with axes,
  automatic or explicit `(min,max)` scales, and a legend.

## Example charts

![World2 charts](img/dynamo_world2.png)

*World2 (`examples/dynamo/world2.dyn`, run `ORIG`): population, pollution
ratio, capital investment, quality of life and non-renewable resources, each
on its own scale group.*

![World3 standard run](img/dynamo_world3_standard.png)

*World3 standard run (`examples/dynamo/runs/standard.dyn`): non-renewable
resources, industrial output and food per capita, population and persistent
pollution.*

![Epidemic model](img/dynamo_epidemic.png)

*The epidemic example (`examples/dynamo/epidemic.dyn`): infected and
susceptible population.*

## Dependency graphs

`--dynamo-graph=<prefix>` writes an SVG dependency graph for every selected run
as `<prefix>_<run>.svg`, and `--dynamo-sector=<name>` restricts the graph to
quantities declared under a matching `NOTE ... SECTOR` heading.

```sh
./cfabric --dynamo-graph=epi examples/dynamo/epidemic.dyn
./cfabric --dynamo-run=STANDARD --dynamo-sector=POPULATION \
    --dynamo-graph=w3pop examples/dynamo/runs/standard.dyn
```

The graph shows levels (boxes), rates (ellipses), auxiliaries (parallelograms)
and supplements (dashed boxes). Solid edges are material flows (rate to level),
dashed edges are information links, and a best-effort `+`/`-` marks the sign of
the link. Constants and table definitions are omitted - they remain in the code
and in the printed tables.

![Epidemic dependency graph](img/dynamo_graph_epidemic.png)

*The epidemic model: ILL is a level, INF and REC are rates, SUSC is an
auxiliary.*

![World2 dependency graph](img/dynamo_graph_world2.png)

*World2 (`ORIG`): the whole model in one graph.*

![World3 population sector](img/dynamo_graph_world3_population.png)

*World3 standard run, population sector only: four age levels (P1-P4) with
their mortality and maturation rates and the M1-M4 multipliers.*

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
- World3 behaviour and calibration context: Pasqualino et al.,
  "Understanding Global Systems Today - A Calibration of the World3-03
  Model between 1995 and 2012", *Sustainability* 7(8):9864-9889, 2015.

The `bfix/dynamo` Go interpreter (AGPL-3.0) is used **only as an external test
oracle**; no code from it is included in CFabric (MIT).

## Verification and known limitations

`make test-dynamo` checks the epidemic model against an independent Euler
simulation and World2 against golden values. `dynamo_oracle_diff.py` runs the
same decks through the bfix interpreter when `BFX_DYNAMO` points at it:

- World2: matches to the printed 6-decimal precision (max relative error
  ~1e-6 over all printed quantities).
- World3: run structure and row counts match for all 33 runs. The
  standard-family runs agree within 0.35%-1.3% over 1900-2100 (the STANDARD
  run's worst relative difference is ~1.3%). A few policy runs diverge more
  where quantities collapse towards zero - e.g. the final non-renewable
  resource fraction of the capital-lifetimes run is 7.7e-5 in the oracle
  versus 0.069 here - and World3 is known to be sensitive to tiny
  perturbations.

The frontend reproduces the classic interpreter's declarative model: a
memoized lazy initializer resolves circular initial values on demand (using
constants and `N` cards as anchors), equations are ordered with Kahn's
algorithm over the dependency graph, and the first epoch resolves old-time
references from the current values.

`CF_DYNAMO_DUMP=1` writes the generated C to stderr for debugging.

Not supported yet: array subscripts and `Z(...)` arrays, `MACRO`/`MEND`,
`SAVE`-style interactive commands, `DELAYP`, and the BASIC-style BYNAMO card
format from the scanned paper (`*Z.CONST` sections, line numbers, `FNTABL`,
`FNSTP`).
